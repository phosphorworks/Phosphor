// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <gpu/SurfaceDecorationController.h>
#include <gpu/PixelReadback.h>

#include <core/Visibility.h>
#include <core/Compositor.h>
#include <core/Trace.h>
#include <gpu/GpuDevice.h>
#include <gpu/Renderer.h>
#include <gpu/ShaderParamDecode.h>

#include <PhosphorShaders/ShaderParamPreamble.h>
#include <PhosphorSurface/DecorationSurfaceRegistry.h>
#include <PhosphorSurface/SurfaceChainCompose.h>
#include <PhosphorSurface/SurfaceWindowStateResolve.h>

#include <QColor>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QObject>

#include <drm_fourcc.h>
#include <wayland-server-protocol.h>

#include <algorithm>
#include <cmath>
#include <memory_resource>
#include <mutex>
#include <ranges>

namespace Phosphor {

namespace {

void ensurePhosphorDecorationSurfacesRegistered()
{
    static std::once_flag once;
    std::call_once(once, []() {
        using PhosphorSurfaceShaders::DecorationSurface;
        PhosphorSurfaceShaders::registerDecorationSurfaces({
            DecorationSurface{QStringLiteral("window.tiled"), false, false},
            DecorationSurface{QStringLiteral("window.snapped"), false, false},
            DecorationSurface{QStringLiteral("window.floating"), false, false},
            DecorationSurface{QStringLiteral("window.maximized"), false, false},
            DecorationSurface{QStringLiteral("window.fullscreen"), false, false},
            DecorationSurface{QStringLiteral("shell.panel"), true, false},
            DecorationSurface{QStringLiteral("shell.overlay"), true, false},
        });
    });
}

[[nodiscard]] QString fallbackSurfaceVertexSource()
{
    return QStringLiteral(
        "#version 450\n"
        "#include <surface_uniforms.glsl>\n"
        "layout(location = 0) in vec2 position;\n"
        "layout(location = 1) in vec2 texCoord;\n"
        "layout(location = 0) out vec2 vTexCoord;\n"
        "void main() {\n"
        "    vTexCoord = texCoord;\n"
        "    gl_Position = qt_Matrix * vec4(position, 0.0, 1.0);\n"
        "}\n");
}

[[nodiscard]] std::uint64_t mixSurfaceHash64(std::uint64_t a, std::uint64_t b) noexcept
{
    std::uint64_t h = a ^ (b + 0x9e3779b97f4a7c15ULL + (a << 6u) + (a >> 2u));
    h = (h ^ (h >> 30u)) * 0xbf58476d1ce4e5b9ULL;
    h = (h ^ (h >> 27u)) * 0x94d049bb133111ebULL;
    return h ^ (h >> 31u);
}

[[nodiscard]] RectI surfaceOutputLogicalBounds(const Compositor& compositor, OutputId outputId,
                                               const OutputFramePlan& plan) noexcept
{
    if (const OutputHot* const oh = compositor.outputs().hot(outputId); oh && !oh->logicalGeometry.isEmpty()) {
        return oh->logicalGeometry;
    }
    const double effScale = (std::isfinite(plan.scale) && plan.scale > 0.01) ? plan.scale : 1.0;
    return RectI{0, 0, std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(plan.pixelWidth / effScale))),
                 std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(plan.pixelHeight / effScale)))};
}

/// The slot of the scalar parameter @p id of a pack. -1 when the pack has none. The parameters take the slots in the
/// order in which the pack declares them, as in SurfaceShaderRegistry::translateSurfaceParams().
[[nodiscard]] int scalarParamSlot(const PhosphorSurfaceShaders::SurfaceShaderEffect& effect, QLatin1StringView id)
{
    int slot = 0;
    for (const auto& param : effect.parameters) {
        if (param.type == QLatin1StringView("color") || !PhosphorShaders::isValidParamId(param.id)) {
            continue;
        }
        if (param.id == id) {
            return slot < static_cast<int>(ShaderParamBlock::kParamVectors * ShaderParamBlock::kParamComponents) ? slot
                                                                                                                 : -1;
        }
        ++slot;
    }
    return -1;
}

/// What moves or fades a decorated view in this frame.
enum class ChainMotion : std::uint8_t {
    None,
    Pack, ///< An animation pack. It gets the decorated window at rest as one picture.
    BuiltIn, ///< A morph or a transform without a pack. The chain goes around the window where it is shown.
};

[[nodiscard]] ChainMotion chainMotion(const Renderer& renderer, const Compositor& compositor, OutputId output,
                                      ViewId viewId)
{
    if (renderer.packDrawsView(compositor, output, viewId)) {
        return ChainMotion::Pack;
    }
    const Transform2DState* const tr = compositor.activeTransform2DForView(viewId);
    const bool isTransformed = tr && (tr->movesOrScales() || tr->curOpacity < 0.999f);
    return isTransformed || compositor.activeLayoutCrossfadeForView(viewId) ? ChainMotion::BuiltIn : ChainMotion::None;
}

[[nodiscard]] bool isSinglePixelSurface(const Compositor& compositor, SurfaceId surface) noexcept
{
    const SurfaceHot* const sh = compositor.surfaces().hot(surface);
    return sh && sh->committed.isSinglePixel;
}

/// Where a morph or a transform without a pack shows @p restFrame, the frame of the window with its title bar.
[[nodiscard]] RectI shownFrameLogical(const Compositor& compositor, ViewId viewId, const RectI& restFrame) noexcept
{
    const ViewHot* const vh = compositor.views().hot(viewId);
    const ViewPlacement placement = viewPlacement(compositor, viewId);
    RectI frame = restFrame;
    if (vh && placement.morph) {
        if (!vh->shaded) {
            // A client can be late for the size of the window. The morph ends at that size.
            frame = RectI::fromEdges(vh->geometry.x, restFrame.y, vh->geometry.right64(), vh->geometry.bottom64());
        }
        frame = placement.morphMap.stretched(frame, /*isContent=*/false);
    }
    return placement.transformed(frame);
}

[[nodiscard]] std::uint32_t surfaceNextOffscreenTargetId(const FramePlan& framePlan) noexcept
{
    std::uint32_t maxId = 999u;
    for (const OffscreenPassPlan& pass : framePlan.offscreenPasses) {
        maxId = std::max(maxId, pass.targetId);
    }
    return maxId + 1u;
}

[[nodiscard]] bool isPopupOrOverrideRedirectSurface(const Compositor& compositor, SurfaceId sid) noexcept
{
    if (!sid.isValid()) {
        return false;
    }
    const SurfaceHot* const sh = compositor.surfaces().hot(sid);
    return sh
        && (sh->role == SurfaceRole::XdgPopup || sh->role == SurfaceRole::InputPopup
            || (sh->role == SurfaceRole::XwaylandSurface && sh->xwaylandOverrideRedirect));
}

[[nodiscard]] bool isPopupContainerNode(const Compositor& compositor, NodeId nodeId) noexcept
{
    const NodeHot* const nh = compositor.scene().hot(nodeId);
    if (!nh) {
        return false;
    }
    if (nh->kind == NodeKind::Surface) {
        return isPopupOrOverrideRedirectSurface(compositor, nh->surface);
    }
    if (nh->kind == NodeKind::Layer) {
        for (NodeId child = nh->firstChild; child.isValid();) {
            const NodeHot* const cnh = compositor.scene().hot(child);
            if (!cnh) {
                break;
            }
            if (cnh->kind == NodeKind::Surface && isPopupOrOverrideRedirectSurface(compositor, cnh->surface)) {
                return true;
            }
            child = cnh->nextSibling;
        }
    }
    return false;
}

void hashSurfaceSubtreeFingerprint(const Compositor& compositor, NodeId nodeId, std::int32_t relX, std::int32_t relY,
                                   float accumOpacity, std::uint64_t& hash, int depth = 0) noexcept
{
    if (!nodeId.isValid() || depth > 32) {
        return;
    }
    const NodeHot* const nh = compositor.scene().hot(nodeId);
    if (!nh || !hasNodeFlag(nh->flags, NodeFlags::Enabled) || isPopupContainerNode(compositor, nodeId)) {
        return;
    }
    const std::int32_t nextX = (depth == 0) ? 0 : (relX + nh->localGeometry.x);
    const std::int32_t nextY = (depth == 0) ? 0 : (relY + nh->localGeometry.y);
    const float nextOpacity = (depth == 0) ? 1.0f : (accumOpacity * std::clamp(nh->opacity, 0.0f, 1.0f));
    if (nh->kind == NodeKind::Surface && nh->surface.isValid()) {
        if (const SurfaceHot* const csh = compositor.surfaces().hot(nh->surface)) {
            hash = mixSurfaceHash64(hash, static_cast<std::uint64_t>(nh->surface.raw));
            hash = mixSurfaceHash64(hash, csh->committed.contentSerial);
            hash = mixSurfaceHash64(hash, csh->committed.mapped ? 1ULL : 0ULL);
            hash = mixSurfaceHash64(hash,
                                    (static_cast<std::uint64_t>(static_cast<std::uint32_t>(nextX)) << 32u)
                                        | static_cast<std::uint32_t>(nextY));
            hash = mixSurfaceHash64(
                hash,
                (static_cast<std::uint64_t>(static_cast<std::uint32_t>(nh->localGeometry.width)) << 32u)
                    | static_cast<std::uint32_t>(nh->localGeometry.height));
            hash = mixSurfaceHash64(hash, static_cast<std::uint64_t>(std::lround(nextOpacity * 1000.0f)));
        }
    }
    for (NodeId child = nh->firstChild; child.isValid();) {
        const NodeHot* const cnh = compositor.scene().hot(child);
        if (!cnh) {
            break;
        }
        hashSurfaceSubtreeFingerprint(compositor, child, nextX, nextY, nextOpacity, hash, depth + 1);
        child = cnh->nextSibling;
    }
}

void appendViewSubtreeCaptureDraws(const Compositor& compositor, const ViewHot& vh, NodeId nodeId,
                                   std::int32_t parentOriginX, std::int32_t parentOriginY, float parentOpacity,
                                   const RectI& outputLogical, const RectI& canvasPx, double scale,
                                   std::pmr::vector<QuadDrawItem>& outDraws,
                                   std::optional<float> opacityOfNode = std::nullopt)
{
    if (!nodeId.isValid()) {
        return;
    }
    const NodeHot* const nh = compositor.scene().hot(nodeId);
    if (!nh || !hasNodeFlag(nh->flags, NodeFlags::Enabled) || isPopupContainerNode(compositor, nodeId)) {
        return;
    }
    const float accumOpacity = parentOpacity * std::clamp(opacityOfNode.value_or(nh->opacity), 0.0f, 1.0f);
    if (accumOpacity <= 0.001f) {
        return;
    }

    const double effScale = (std::isfinite(scale) && scale > 0.01) ? scale : 1.0;
    const RectI globalGeom{parentOriginX + nh->localGeometry.x, parentOriginY + nh->localGeometry.y,
                           nh->localGeometry.width, nh->localGeometry.height};
    // The same pixels as on the output, so a window does not move when its chain needs a capture.
    const RectI dstPx =
        logicalToOutputPixelsUnclamped(globalGeom, outputLogical, effScale).translated(-canvasPx.x, -canvasPx.y);
    if (!dstPx.isEmpty()) {
        std::array<std::uint16_t, 4> scaledRadii{0, 0, 0, 0};
        for (std::size_t c = 0; c < 4; ++c) {
            scaledRadii[c] = static_cast<std::uint16_t>(
                std::clamp<long>(std::lround(static_cast<double>(nh->cornerRadii[c]) * effScale), 0, 65535));
        }
        const auto reachPx = static_cast<std::int32_t>(std::lround(nh->cornerReach * effScale));

        if (nh->kind == NodeKind::Surface && nh->surface.isValid()) {
            if (const SurfaceHot* const sh = compositor.surfaces().hot(nh->surface); sh && sh->committed.mapped) {
                QuadDrawItem item;
                item.node = nodeId;
                item.dstPixels = dstPx;
                item.cornerRadiiPx = scaledRadii;
                item.cornerReachPx = reachPx;
                item.opacity = accumOpacity;
                item.hasColorDescription = sh->committed.hasColorDescription;
                item.colorDescription = sh->committed.colorDescription;
                item.renderIntent = sh->committed.renderIntent;
                item.colorRepresentation = sh->committed.colorRepresentation;
                if (sh->committed.isSinglePixel) {
                    item.op = DrawOpKind::SolidRect;
                    // CommittedSurfaceHot::singlePixelRgba is already normalized premultiplied [0, 1].
                    item.colorRgba = sh->committed.singlePixelRgba;
                    item.opaque = (sh->committed.singlePixelRgba[3] >= 0.999f && item.opacity >= 0.999f
                                   && scaledRadii == std::array<std::uint16_t, 4>{0, 0, 0, 0});
                } else {
                    item.op = DrawOpKind::TexturedSurface;
                    item.surface = nh->surface;
                    item.buffer = sh->committed.buffer;
                    item.bufferTransform = sh->committed.bufferTransform;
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
                            item.srcUv = {
                                static_cast<float>(sh->committed.viewportSrcX / baseW),
                                static_cast<float>(sh->committed.viewportSrcY / baseH),
                                static_cast<float>((sh->committed.viewportSrcX + sh->committed.viewportSrcW) / baseW),
                                static_cast<float>((sh->committed.viewportSrcY + sh->committed.viewportSrcH) / baseH),
                            };
                        }
                    }
                    if (sh->committed.isShm) {
                        const std::uint32_t fmt = sh->committed.shmFormat;
                        if (fmt == WL_SHM_FORMAT_XRGB8888 || fmt == WL_SHM_FORMAT_XBGR8888) {
                            item.formatFlags = QuadFormatFlags::IgnoreAlpha;
                            item.opaque =
                                (item.opacity >= 0.999f && scaledRadii == std::array<std::uint16_t, 4>{0, 0, 0, 0});
                        }
                    } else if (sh->committed.isDmabuf) {
                        item.drmFormat = sh->committed.drmFormat;
                        if (isDrmFormatOpaque(sh->committed.drmFormat)) {
                            item.formatFlags = item.formatFlags | QuadFormatFlags::IgnoreAlpha;
                            item.opaque =
                                (item.opacity >= 0.999f && scaledRadii == std::array<std::uint16_t, 4>{0, 0, 0, 0});
                        }
                        if (isSwizzled10BitDrmFormat(sh->committed.drmFormat)) {
                            item.formatFlags = item.formatFlags | QuadFormatFlags::SwizzleRB;
                        }
                        if ((sh->committed.dmabufFlags & kDmabufFlagYInvert) != 0) {
                            item.formatFlags = item.formatFlags | QuadFormatFlags::YInvert;
                        }
                    }
                }
                outDraws.push_back(item);
            }
        } else if (nh->kind == NodeKind::Overlay && nh->externalTextureId != 0) {
            QuadDrawItem item;
            item.op = DrawOpKind::ExternalTexture;
            item.node = nodeId;
            item.externalTextureId = nh->externalTextureId;
            item.dstPixels = dstPx;
            item.cornerRadiiPx = scaledRadii;
            item.cornerReachPx = reachPx;
            item.opacity = accumOpacity;
            item.opaque = false;
            outDraws.push_back(item);
        } else if (nh->kind == NodeKind::Rect) {
            QuadDrawItem item;
            item.op = DrawOpKind::SolidRect;
            item.node = nodeId;
            item.dstPixels = dstPx;
            item.cornerRadiiPx = scaledRadii;
            item.cornerReachPx = reachPx;
            item.colorRgba = nh->colorRgba;
            item.opacity = accumOpacity;
            item.opaque = (nh->colorRgba[3] >= 0.999f && accumOpacity >= 0.999f
                           && scaledRadii == std::array<std::uint16_t, 4>{0, 0, 0, 0});
            outDraws.push_back(item);
        }
    }

    for (NodeId child = nh->firstChild; child.isValid();) {
        const NodeHot* const cnh = compositor.scene().hot(child);
        if (!cnh) {
            break;
        }
        appendViewSubtreeCaptureDraws(compositor, vh, child, globalGeom.x, globalGeom.y, accumOpacity, outputLogical,
                                      canvasPx, effScale, outDraws);
        child = cnh->nextSibling;
    }
}

/// True if a surface that appendViewSubtreeCaptureDraws() draws has colors that sRGB cannot hold.
[[nodiscard]] bool hasWideContent(const Compositor& compositor, NodeId nodeId)
{
    const NodeHot* const nh = compositor.scene().hot(nodeId);
    if (!nh || !hasNodeFlag(nh->flags, NodeFlags::Enabled) || isPopupContainerNode(compositor, nodeId)) {
        return false;
    }
    if (nh->kind == NodeKind::Surface) {
        const SurfaceHot* const sh = nh->surface.isValid() ? compositor.surfaces().hot(nh->surface) : nullptr;
        if (sh && sh->committed.mapped && sh->committed.hasColorDescription
            && !sh->committed.colorDescription.isDefaultSrgb()) {
            return true;
        }
    }
    for (NodeId child = nh->firstChild; child.isValid();) {
        const NodeHot* const cnh = compositor.scene().hot(child);
        if (!cnh) {
            break;
        }
        if (hasWideContent(compositor, child)) {
            return true;
        }
        child = cnh->nextSibling;
    }
    return false;
}

[[nodiscard]] bool hasEngagedChainInTree(const PhosphorSurfaceShaders::DecorationProfileTree& tree, const QString& path)
{
    if (tree.baseline().chain.has_value()) {
        return true;
    }
    QString cur = path;
    while (!cur.isEmpty()) {
        if (tree.hasOverride(cur) && tree.directOverride(cur).chain.has_value()) {
            return true;
        }
        const qsizetype dot = cur.lastIndexOf(QLatin1Char('.'));
        if (dot <= 0) {
            break;
        }
        cur.truncate(dot);
    }
    return false;
}

/// The colors of the live theme for a pack that asks for them.
PhosphorSurfaceShaders::SurfaceThemeColors themeColorsOf(const DecorationPalette& palette)
{
    const auto toColor = [](const std::array<float, 4>& c) {
        return QColor::fromRgbF(std::clamp(c[0], 0.0f, 1.0f), std::clamp(c[1], 0.0f, 1.0f),
                                std::clamp(c[2], 0.0f, 1.0f), std::clamp(c[3], 0.0f, 1.0f));
    };
    PhosphorSurfaceShaders::SurfaceThemeColors colors;
    colors.accent = toColor(palette.accent);
    colors.inactive = toColor(palette.muted);
    colors.background = toColor(palette.surface);
    colors.foreground = toColor(palette.text);
    return colors;
}

} // namespace

SurfaceDecorationController::SurfaceDecorationController()
{
    ensurePhosphorDecorationSurfacesRegistered();

    m_effectsChangedConn =
        QObject::connect(&m_registry, &PhosphorSurfaceShaders::SurfaceShaderRegistry::effectsChanged, [this]() {
            onRegistryEffectsChanged();
        });
    m_presetsChangedConn = QObject::connect(&m_presetRegistry, &PhosphorShaders::ShaderPresetRegistry::presetsChanged,
                                            [this](PhosphorShaders::ShaderFamily family, const QString&) {
                                                if (family == PhosphorShaders::ShaderFamily::Surface) {
                                                    onPresetsChanged();
                                                }
                                            });
}

SurfaceDecorationController::~SurfaceDecorationController()
{
    QObject::disconnect(m_effectsChangedConn);
    QObject::disconnect(m_presetsChangedConn);
    detach();
}

void SurfaceDecorationController::attach(Compositor& compositor, Renderer& renderer)
{
    detach();
    m_compositor = &compositor;
    m_renderer = &renderer;
    m_lastActivityNs = compositor.currentMonotonicNs();
    m_lastPointerX = compositor.input().pointerX();
    m_lastPointerY = compositor.input().pointerY();
    m_lastActiveView = compositor.activeView();

    m_renderer->setSurfacePreFrameCallback(&SurfaceDecorationController::handlePreFrame, this);
    m_passStageId = m_renderer->addPassStage(PassStageKind::SurfaceDecoration,
                                             &SurfaceDecorationController::handleSurfaceAugment, this);
    m_renderer->setSurfaceCompositeCaptureCallback(&SurfaceDecorationController::handleSurfaceCapture, this);
    m_renderer->setSurfaceDeviceResetCallbacks(&SurfaceDecorationController::handleBeforeDeviceReset,
                                               &SurfaceDecorationController::handleAfterDeviceReset, this);
    if (m_registry.hasEffect(QStringLiteral("border"))) {
        (void)requestBakePack(QStringLiteral("border"));
    }
    if (m_registry.hasEffect(QStringLiteral("shadow"))) {
        (void)requestBakePack(QStringLiteral("shadow"));
    }
}

void SurfaceDecorationController::detach()
{
    const bool canDefer = m_renderer && m_renderer->isInitialized() && m_renderer->device() != nullptr;
    releaseAllChainCaches(canDefer);
    m_chromeCache.releaseGpuResources(m_compositor, m_renderer, canDefer);
    if (m_renderer) {
        m_renderer->setSurfacePreFrameCallback(nullptr, nullptr);
        if (m_passStageId != 0) {
            (void)m_renderer->removePassStage(m_passStageId);
        }
        m_renderer->setSurfaceCompositeCaptureCallback(nullptr, nullptr);
        m_renderer->setSurfaceDeviceResetCallbacks(nullptr, nullptr, nullptr);
    }
    m_passStageId = 0;
    m_viewRuleOverrides.clear();
    syncBorderRules();
    m_compositor = nullptr;
    m_renderer = nullptr;
    m_packProgramIds.clear();
    m_sharedBackdropProgramIds.clear();
    m_resolvedChains.clear();
    m_tickTiled.clear();
    m_cachedTextureHandles.clear();
    m_lastPaddedCanvasByView.clear();
    m_outputsWithMovedChain.clear();
    m_viewClocks.clear();
    m_lastSeenContentSerials.clear();
    m_lastViewLiftTier.clear();
}

void SurfaceDecorationController::setViewRuleOverrides(ViewId viewId, ViewRuleOverrides overrides)
{
    if (!viewId.isValid()) {
        return;
    }
    if (overrides.isEmpty()) {
        clearViewRuleOverrides(viewId);
        return;
    }
    if (const auto it = m_viewRuleOverrides.find(viewId); it != m_viewRuleOverrides.end() && it->second == overrides) {
        return;
    }
    m_viewRuleOverrides[viewId] = std::move(overrides);
    ++m_configRevision;
    syncBorderRules();
    invalidateChainCaches();
    if (m_compositor) {
        m_compositor->damageAllOutputs();
    }
}

void SurfaceDecorationController::clearViewRuleOverrides(ViewId viewId)
{
    if (m_viewRuleOverrides.erase(viewId) > 0) {
        ++m_configRevision;
        syncBorderRules();
        invalidateChainCaches();
        if (m_compositor) {
            m_compositor->damageAllOutputs();
        }
    }
}

void SurfaceDecorationController::syncBorderRules()
{
    if (!m_compositor) {
        return;
    }
    bool changed = false;
    for (const ViewId vid : m_compositor->views().ids()) {
        WindowBorderRule border;
        const auto it = m_viewRuleOverrides.find(vid);
        if (it != m_viewRuleOverrides.end() && !m_compositor->isRuleShieldedView(vid)) {
            const ViewRuleOverrides& rule = it->second;
            const bool hasBorder =
                rule.borderWidth.has_value() || rule.borderRadius.has_value() || rule.borderVisible.value_or(false);
            if (hasBorder && !rule.excluded && !rule.hasChainOverride
                && !hasEngagedChainInTree(m_decorationTree, surfacePathForView(*m_compositor, vid))) {
                // A border that the rule hides covers nothing, so only the corners stay.
                if (rule.borderVisible.value_or(true)) {
                    border.width = static_cast<std::int16_t>(std::clamp(rule.borderWidth.value_or(-1), -1, 20));
                }
                border.radius = static_cast<std::int16_t>(std::clamp(rule.borderRadius.value_or(-1), -1, 50));
                border.shown = rule.borderVisible.value_or(false);
            }
        }
        changed = m_compositor->setViewBorderRule(vid, border) || changed;
    }
    if (changed) {
        ++m_configRevision;
    }
}

void SurfaceDecorationController::addPackSearchPath(const QString& path, PhosphorFsLoader::LiveReload liveReload)
{
    m_registry.addSearchPath(path, liveReload);
    PhosphorShaders::seedPackPresets(m_presetRegistry, PhosphorShaders::ShaderFamily::Surface,
                                     m_registry.availableEffects());
}

void SurfaceDecorationController::addPackSearchPaths(const QStringList& paths, PhosphorFsLoader::LiveReload liveReload)
{
    m_registry.addSearchPaths(paths, liveReload);
    PhosphorShaders::seedPackPresets(m_presetRegistry, PhosphorShaders::ShaderFamily::Surface,
                                     m_registry.availableEffects());
}

QStringList SurfaceDecorationController::availablePackIds() const
{
    return m_registry.effectIds();
}

void SurfaceDecorationController::setDecorationTree(const PhosphorSurfaceShaders::DecorationProfileTree& tree)
{
    if (m_decorationTree == tree) {
        return;
    }
    m_decorationTree = tree;
    ++m_configRevision;
    syncBorderRules();
    invalidateChainCaches();
    if (m_compositor) {
        m_compositor->damageAllOutputs();
    }
}

void SurfaceDecorationController::setPerformancePolicy(const PerformancePolicy& policy)
{
    static constexpr double kMinBlurScaleMultiplier = 0.25;
    static constexpr double kMaxBlurScaleMultiplier = 2.0;
    PerformancePolicy clamped = policy;
    const double rawBlurMult = std::isfinite(policy.blurScaleMultiplier) ? policy.blurScaleMultiplier : 1.0;
    clamped.blurScaleMultiplier = std::clamp(rawBlurMult, kMinBlurScaleMultiplier, kMaxBlurScaleMultiplier);
    if (m_policy == clamped) {
        return;
    }
    m_policy = clamped;
    ++m_configRevision;
    invalidateChainCaches();
    if (m_compositor) {
        m_compositor->damageAllOutputs();
    }
}

void SurfaceDecorationController::notifyActivity(std::uint64_t nowNs) noexcept
{
    if (nowNs > m_lastActivityNs) {
        m_lastActivityNs = nowNs;
    }
}

void SurfaceDecorationController::invalidateChainCaches()
{
    for (auto& [key, entry] : m_chainCaches) {
        entry.valid = false;
    }
}

void SurfaceDecorationController::onRegistryEffectsChanged()
{
    PhosphorShaders::seedPackPresets(m_presetRegistry, PhosphorShaders::ShaderFamily::Surface,
                                     m_registry.availableEffects());
    m_packProgramIds.clear();
    m_sharedBackdropProgramIds.clear();
    m_resolvedChains.clear();
    m_tickTiled.clear();
    m_cachedTextureHandles.clear();
    ++m_configRevision;
    invalidateChainCaches();
    if (m_renderer) {
        if (m_registry.hasEffect(QStringLiteral("border"))) {
            (void)requestBakePack(QStringLiteral("border"));
        }
        if (m_registry.hasEffect(QStringLiteral("shadow"))) {
            (void)requestBakePack(QStringLiteral("shadow"));
        }
    }
    if (m_compositor) {
        m_compositor->damageAllOutputs();
    }
}

void SurfaceDecorationController::onPresetsChanged()
{
    ++m_configRevision;
    invalidateChainCaches();
    if (m_compositor) {
        m_compositor->damageAllOutputs();
    }
}

ShaderParamBlock SurfaceDecorationController::translateParams(const PhosphorSurfaceShaders::SurfaceShaderEffect& effect,
                                                              const QVariantMap& friendlyParams)
{
    return decodeShaderParamBlock(
        PhosphorSurfaceShaders::SurfaceShaderRegistry::translateSurfaceParams(effect, friendlyParams));
}

ShaderProgramSpec
SurfaceDecorationController::buildProgramSpec(const PhosphorSurfaceShaders::SurfaceShaderEffect& effect) const
{
    ShaderProgramSpec spec;
    spec.packId = QStringLiteral("surface:") + effect.id;

    QStringList includes;
    auto addIncludeDir = [&includes](const QString& dirPath) {
        const QFileInfo fi(dirPath);
        if (!fi.exists() || !fi.isDir()) {
            return;
        }
        const QString canon = fi.canonicalFilePath().isEmpty() ? fi.absoluteFilePath() : fi.canonicalFilePath();
        if (!canon.isEmpty() && !includes.contains(canon)) {
            includes.append(canon);
        }
    };

    if (!effect.sourceDir.isEmpty()) {
        addIncludeDir(effect.sourceDir);
        addIncludeDir(QDir(effect.sourceDir).filePath(QStringLiteral("../shared")));
    }
    for (const QString& searchDir : m_registry.searchPaths()) {
        addIncludeDir(QDir(searchDir).filePath(QStringLiteral("shared")));
    }
    spec.includePaths = includes;

    const QDir effectDir(effect.sourceDir);
    if (!effect.vertexShaderPath.isEmpty()) {
        spec.vertexShaderPath = QFileInfo(effect.vertexShaderPath).isAbsolute()
            ? effect.vertexShaderPath
            : effectDir.filePath(effect.vertexShaderPath);
    } else {
        QString sharedVert;
        for (const QString& dir : includes) {
            const QString candidate = QDir(dir).filePath(QStringLiteral("surface.vert"));
            if (QFileInfo::exists(candidate)) {
                sharedVert = candidate;
                break;
            }
        }
        if (!sharedVert.isEmpty()) {
            spec.vertexShaderPath = sharedVert;
        } else {
            spec.vertexSource = fallbackSurfaceVertexSource();
        }
    }

    spec.fragmentShaderPath = QFileInfo(effect.fragmentShaderPath).isAbsolute()
        ? effect.fragmentShaderPath
        : effectDir.filePath(effect.fragmentShaderPath);
    spec.paramPreamble = PhosphorSurfaceShaders::SurfaceShaderRegistry::paramPreamble(effect);
    spec.entryPrologue = PhosphorSurfaceShaders::SurfaceShaderRegistry::surfaceEntryPrologue();
    spec.entryCandidates = PhosphorSurfaceShaders::SurfaceShaderRegistry::surfaceEntryCandidates();

    if (effect.isMultipass && !effect.bufferShaderPaths.isEmpty()) {
        const int cap = std::min<int>(static_cast<int>(effect.bufferShaderPaths.size()),
                                      PhosphorSurfaceShaders::SurfaceShaderEffect::kMaxBufferPasses);
        for (int i = 0; i < cap; ++i) {
            const QString& rawPath = effect.bufferShaderPaths[i];
            if (PhosphorSurfaceShaders::SurfaceShaderRegistry::isBuiltinBufferShader(rawPath)) {
                const QString resolved = PhosphorSurfaceShaders::SurfaceShaderRegistry::resolveBuiltinBufferShader(
                    rawPath, effect.sourceDir);
                if (!resolved.isEmpty()) {
                    spec.bufferShaderPaths.append(resolved);
                }
            } else if (QFileInfo(rawPath).isAbsolute()) {
                spec.bufferShaderPaths.append(rawPath);
            } else {
                spec.bufferShaderPaths.append(effectDir.filePath(rawPath));
            }
        }
    }
    return spec;
}

bool SurfaceDecorationController::isSharedKawaseBackdropPack(
    const PhosphorSurfaceShaders::SurfaceShaderEffect& effect) noexcept
{
    if (!effect.isValid() || !effect.needsBackdrop || !effect.isMultipass || effect.bufferFeedback
        || effect.bufferShaderPaths.isEmpty()) {
        return false;
    }
    for (const QString& rawPath : effect.bufferShaderPaths) {
        const bool isBuiltinKawase = rawPath.startsWith(QLatin1StringView("builtin:kawase-"))
            || QFileInfo(rawPath).fileName().startsWith(QLatin1StringView("kawase_"));
        if (!isBuiltinKawase) {
            return false;
        }
    }
    return true;
}

bool SurfaceDecorationController::isMainPassLiftablePackId(const QString& packId) noexcept
{
    return packId == QLatin1StringView("border") || packId == QLatin1StringView("border-rgb")
        || packId == QLatin1StringView("shadow") || packId == QLatin1StringView("glow")
        || packId == QLatin1StringView("opacity-tint");
}

ShaderLiftTier SurfaceDecorationController::lastLiftTierForView(ViewId viewId) const noexcept
{
    if (const auto it = m_lastViewLiftTier.find(viewId); it != m_lastViewLiftTier.end()) {
        return it->second;
    }
    return ShaderLiftTier::ZeroCopy;
}

ShaderProgramSpec SurfaceDecorationController::buildSharedBackdropProgramSpec(
    const PhosphorSurfaceShaders::SurfaceShaderEffect& effect) const
{
    ShaderProgramSpec spec = buildProgramSpec(effect);
    spec.packId = QStringLiteral("surface-shared-backdrop:") + effect.id;
    spec.bufferShaderPaths.clear();
    spec.bufferSources.clear();
    if (spec.fragmentShaderPath.isEmpty()) {
        return ShaderProgramSpec{};
    }
    QFile f(spec.fragmentShaderPath);
    if (!f.open(QIODevice::ReadOnly)) {
        return ShaderProgramSpec{};
    }
    const QString src = QString::fromUtf8(f.readAll());
    if (!AsyncShaderBaker::canRemapSharedBlurredBackdrop(src)) {
        return ShaderProgramSpec{};
    }
    spec.remapSharedBlurredBackdrop = true;
    return spec;
}

bool SurfaceDecorationController::canLiftDirectSurface(const Compositor& compositor, ViewId viewId) const noexcept
{
    if (!compositor.canUseZeroCopyTransformerFastPath(viewId)) {
        return false;
    }
    const ViewHot* const vh = compositor.views().hot(viewId);
    if (!vh || !vh->surface.isValid() || vh->croppedLateClient) {
        return false;
    }
    const SurfaceHot* const sh = compositor.surfaces().hot(vh->surface);
    if (!sh || !sh->committed.mapped || sh->committed.isSinglePixel || !sh->committed.buffer.isValid()) {
        return false;
    }
    if (sh->committed.bufferTransform != WL_OUTPUT_TRANSFORM_NORMAL || sh->committed.hasViewportSource) {
        return false;
    }
    if (sh->committed.alphaMultiplier < 0.999f || sh->committed.hasColorDescription) {
        return false;
    }
    if (sh->committed.colorRepresentation.alphaMode != AlphaMode::PremultipliedElectrical) {
        return false;
    }
    const NodeHot* const cnh = compositor.scene().hot(sh->contentNode);
    if (!cnh || cnh->localGeometry.x != 0 || cnh->localGeometry.y != 0) {
        return false;
    }
    // The lifted surface quad is the frame. A window geometry inset in the surface (client-side shadows) is not.
    if (const RectI wg = compositor.viewWindowGeometry(viewId); !wg.isEmpty()
        && (wg.x != 0 || wg.y != 0 || wg.width != cnh->localGeometry.width || wg.height != cnh->localGeometry.height)) {
        return false;
    }
    if (sh->committed.isShm) {
        const std::uint32_t fmt = sh->committed.shmFormat;
        return fmt == WL_SHM_FORMAT_ARGB8888 || fmt == WL_SHM_FORMAT_ABGR8888;
    }
    if (sh->committed.isDmabuf) {
        if (isDrmFormatOpaque(sh->committed.drmFormat)) {
            return false;
        }
        if (isSwizzled10BitDrmFormat(sh->committed.drmFormat)) {
            return false;
        }
        if ((sh->committed.dmabufFlags & kDmabufFlagYInvert) != 0) {
            return false;
        }
        return true;
    }
    return false;
}

std::uint64_t SurfaceDecorationController::requestBakeSharedBackdropPack(const QString& packId)
{
    if (!m_renderer || packId.isEmpty() || !m_registry.hasEffect(packId)) {
        return 0;
    }
    if (const auto it = m_sharedBackdropProgramIds.constFind(packId); it != m_sharedBackdropProgramIds.constEnd()) {
        return it.value();
    }
    const PhosphorSurfaceShaders::SurfaceShaderEffect effect = m_registry.effect(packId);
    if (!isSharedKawaseBackdropPack(effect)) {
        m_sharedBackdropProgramIds.insert(packId, 0);
        return 0;
    }
    const ShaderProgramSpec spec = buildSharedBackdropProgramSpec(effect);
    if (spec.fragmentShaderPath.isEmpty() || !spec.remapSharedBlurredBackdrop) {
        m_sharedBackdropProgramIds.insert(packId, 0);
        return 0;
    }
    const std::uint64_t progId = m_renderer->shaderBaker().requestCompile(spec);
    if (progId != 0) {
        m_sharedBackdropProgramIds.insert(packId, progId);
    }
    return progId;
}

std::uint64_t SurfaceDecorationController::requestBakePack(const QString& packId)
{
    if (!m_renderer || packId.isEmpty() || !m_registry.hasEffect(packId)) {
        return 0;
    }
    if (const auto it = m_packProgramIds.constFind(packId); it != m_packProgramIds.constEnd() && it.value() != 0) {
        return it.value();
    }
    const PhosphorSurfaceShaders::SurfaceShaderEffect effect = m_registry.effect(packId);
    if (!effect.isValid()) {
        return 0;
    }
    const ShaderProgramSpec spec = buildProgramSpec(effect);
    const std::uint64_t progId = m_renderer->shaderBaker().requestCompile(spec);
    if (progId != 0) {
        m_packProgramIds.insert(packId, progId);
    }
    if (isSharedKawaseBackdropPack(effect)) {
        (void)requestBakeSharedBackdropPack(packId);
    }
    return progId;
}

int SurfaceDecorationController::requestBakeAllPacks()
{
    int count = 0;
    for (const QString& id : m_registry.effectIds()) {
        if (requestBakePack(id) != 0) {
            ++count;
        }
    }
    return count;
}

QString SurfaceDecorationController::surfacePathForView(const Compositor& compositor, ViewId viewId) const
{
    const ViewHot* const vh = compositor.views().hot(viewId);
    if (!vh) {
        return QStringLiteral("window.tiled");
    }
    if (compositor.isViewFullscreen(viewId) && m_decorationTree.hasOverride(QStringLiteral("window.fullscreen"))) {
        return QStringLiteral("window.fullscreen");
    }
    if (compositor.isViewMaximized(viewId) && m_decorationTree.hasOverride(QStringLiteral("window.maximized"))) {
        return QStringLiteral("window.maximized");
    }
    if (vh->floating) {
        return QStringLiteral("window.floating");
    }
    if (m_decorationTree.hasOverride(QStringLiteral("window.snapped"))
        && !m_decorationTree.hasOverride(QStringLiteral("window.tiled"))) {
        return QStringLiteral("window.snapped");
    }
    return QStringLiteral("window.tiled");
}

RectI SurfaceDecorationController::viewFrameLogical(const Compositor& compositor, ViewId viewId) const noexcept
{
    const ViewHot* const vh = compositor.views().hot(viewId);
    if (!vh || vh->geometry.isEmpty()) {
        return RectI{};
    }
    const DecorationStyle& style = compositor.decorationStyle();
    const std::int32_t tbH = style.resolvedTitleBarHeight();
    const bool hasSsdTitlebar =
        style.enabled && vh->serverDecorations && !vh->noBorder && !compositor.isViewFullscreen(viewId) && tbH > 0;
    std::int32_t bodyW = vh->geometry.width;
    std::int32_t bodyH = vh->geometry.height;
    if (vh->shaded) {
        bodyH = 0;
    } else if (vh->surface.isValid()) {
        if (const SurfaceHot* const sh = compositor.surfaces().hot(vh->surface); sh && sh->committed.mapped) {
            // The committed frame is the xdg window geometry. A view without one fills its surface.
            const RectI windowGeometry = compositor.viewWindowGeometry(viewId);
            const NodeHot* const cnh = sh->contentNode.isValid() ? compositor.scene().hot(sh->contentNode) : nullptr;
            const std::int32_t contentW = !windowGeometry.isEmpty() ? windowGeometry.width
                : (cnh && cnh->localGeometry.width > 0)             ? cnh->localGeometry.width
                                                                    : sh->committed.surfaceWidth;
            const std::int32_t contentH = !windowGeometry.isEmpty() ? windowGeometry.height
                : (cnh && cnh->localGeometry.height > 0)            ? cnh->localGeometry.height
                                                                    : sh->committed.surfaceHeight;
            if (contentW > 0 && contentH > 0) {
                if (vh->croppedLateClient) {
                    bodyW = std::min(bodyW, contentW);
                    bodyH = std::min(bodyH, contentH);
                } else {
                    bodyW = contentW;
                    bodyH = contentH;
                }
            }
        }
    }
    if (!hasSsdTitlebar) {
        return RectI{vh->geometry.x, vh->geometry.y, bodyW, bodyH};
    }
    return RectI{vh->geometry.x, vh->geometry.y - tbH, std::max(bodyW, vh->geometry.width), bodyH + tbH};
}

std::uint64_t SurfaceDecorationController::computeViewContentFingerprint(const Compositor& compositor,
                                                                         ViewId viewId) const noexcept
{
    const ViewHot* const vh = compositor.views().hot(viewId);
    if (!vh || !vh->surface.isValid()) {
        return 0;
    }
    std::uint64_t h = 0x517cc1b727220a95ULL;
    if (const SurfaceHot* const sh = compositor.surfaces().hot(vh->surface)) {
        h = mixSurfaceHash64(h, sh->committed.contentSerial);
        if (sh->containerNode.isValid()) {
            hashSurfaceSubtreeFingerprint(compositor, sh->containerNode, 0, 0, 1.0f, h);
        }
    }
    return h;
}

namespace {

/// The state of a view that resolveViewChainUncached() reads, as bits of ChainInputsKey::viewBits.
enum ChainViewBit : std::uint32_t {
    ChainViewMapped = 1u << 0,
    ChainViewHasGeometry = 1u << 1,
    ChainViewDecorationsExcluded = 1u << 2,
    ChainViewOutputFullscreen = 1u << 3,
    ChainViewRuleShielded = 1u << 4,
    ChainViewFullscreen = 1u << 5,
    ChainViewMaximized = 1u << 6,
    ChainViewFloating = 1u << 7,
    ChainViewServerDecorations = 1u << 8,
    ChainViewNoBorder = 1u << 9,
    ChainViewUrgent = 1u << 10,
    ChainViewActive = 1u << 11,
    ChainViewTiled = 1u << 12,
};

} // namespace

bool SurfaceDecorationController::viewTiled(const Compositor& compositor, ViewId viewId) const noexcept
{
    if (const auto it = m_tickTiled.find(viewId); it != m_tickTiled.end()) {
        return it->second;
    }
    return compositor.isViewTiled(viewId);
}

SurfaceDecorationController::ChainInputsKey
SurfaceDecorationController::buildChainInputsKey(const Compositor& compositor, ViewId viewId) const noexcept
{
    ChainInputsKey key;
    key.configRevision = m_configRevision;
    key.bakerRevision = m_renderer ? m_renderer->shaderBaker().revision() : 0;
    key.themeRevision = compositor.decorationStyle().themeRevision;
    const ViewHot* const vh = compositor.views().hot(viewId);
    if (!vh) {
        return key;
    }
    const auto bit = [&key](bool on, ChainViewBit b) noexcept {
        if (on) {
            key.viewBits |= b;
        }
    };
    bit(vh->mapped, ChainViewMapped);
    bit(!vh->geometry.isEmpty(), ChainViewHasGeometry);
    bit(vh->decorationsExcluded, ChainViewDecorationsExcluded);
    bit(m_policy.suppressWhileFullscreen && vh->output.isValid() && compositor.outputHasFullscreenView(vh->output),
        ChainViewOutputFullscreen);
    bit(compositor.isRuleShieldedView(viewId), ChainViewRuleShielded);
    bit(compositor.isViewFullscreen(viewId), ChainViewFullscreen);
    bit(compositor.isViewMaximized(viewId), ChainViewMaximized);
    bit(vh->floating, ChainViewFloating);
    bit(vh->serverDecorations, ChainViewServerDecorations);
    bit(vh->noBorder, ChainViewNoBorder);
    bit(vh->urgent, ChainViewUrgent);
    bit(compositor.activeView() == viewId, ChainViewActive);
    bit(viewTiled(compositor, viewId), ChainViewTiled);
    return key;
}

const SurfaceDecorationController::ResolvedChain*
SurfaceDecorationController::cachedViewChain(const Compositor& compositor, ViewId viewId)
{
    const ChainInputsKey inputs = buildChainInputsKey(compositor, viewId);
    ResolvedChainCacheEntry& entry = m_resolvedChains[viewId];
    if (entry.inputs != inputs) {
        ++m_chainResolveCount;
        entry.resolved = resolveViewChainUncached(compositor, viewId, entry.chain);
        // Store the key from before the resolve. A bake that ends during the resolve moves the baker
        // revision, and the next call then resolves once more with the new bake state.
        entry.inputs = inputs;
    }
    return entry.resolved ? &entry.chain : nullptr;
}

bool SurfaceDecorationController::resolveViewChainUncached(const Compositor& compositor, ViewId viewId,
                                                           ResolvedChain& outChain)
{
    outChain = ResolvedChain{};
    if (!m_renderer) {
        return false;
    }
    const ViewHot* const vh = compositor.views().hot(viewId);
    if (!vh || !vh->mapped || vh->geometry.isEmpty()) {
        return false;
    }
    if (vh->decorationsExcluded) {
        return false;
    }
    if (m_policy.suppressWhileFullscreen && vh->output.isValid() && compositor.outputHasFullscreenView(vh->output)) {
        return false;
    }

    const ViewRuleOverrides* ruleOv = nullptr;
    if (!compositor.isRuleShieldedView(viewId)) {
        if (const auto vit = m_viewRuleOverrides.find(viewId); vit != m_viewRuleOverrides.end()) {
            if (vit->second.excluded) {
                return false;
            }
            ruleOv = &vit->second;
        }
    }

    const QString path = surfacePathForView(compositor, viewId);
    const PhosphorSurfaceShaders::DecorationProfile rawProfile = m_decorationTree.resolve(path);
    const PhosphorSurfaceShaders::DecorationProfile flatProfile = PhosphorSurfaceShaders::withPresetsResolved(
        rawProfile, m_presetRegistry, PhosphorShaders::ShaderFamily::Surface);

    QStringList enabledIds = flatProfile.enabledChain();
    QVariantMap allPackParams = flatProfile.effectiveParameters();

    const PhosphorSurfaceShaders::SurfaceThemeColors themeColors = themeColorsOf(compositor.decorationPalette());
    const auto resolveRuleColorToken = [](const QString& raw, const QColor& systemColor) -> QString {
        if (raw.compare(QLatin1StringView("accent"), Qt::CaseInsensitive) == 0) {
            return systemColor.isValid() ? systemColor.name(QColor::HexArgb) : QString();
        }
        return raw;
    };
    struct RuleBorderColors
    {
        QString active;
        QString inactive;
    };
    // A rule with only the active color sets both.
    const auto ruleBorderColors = [&](const ViewRuleOverrides& rule) {
        RuleBorderColors colors;
        if (rule.borderColorActive.has_value()) {
            colors.active = resolveRuleColorToken(*rule.borderColorActive, themeColors.accent);
        }
        if (rule.borderColorInactive.has_value()) {
            colors.inactive = resolveRuleColorToken(*rule.borderColorInactive, themeColors.inactive);
        } else {
            colors.inactive = colors.active;
        }
        return colors;
    };

    const bool isMaximized = compositor.isViewMaximized(viewId) || compositor.isViewFullscreen(viewId);
    // The style draws the border and the shadow of a window with decorations of the compositor, unless a profile or a
    // rule sets a chain. A rule can still change that border, or put a tint in the chain.
    const bool styleDrawsBorder = compositor.decorationStyle().enabled && vh->serverDecorations && !vh->noBorder
        && !isMaximized && (!ruleOv || !ruleOv->hasChainOverride) && !hasEngagedChainInTree(m_decorationTree, path);

    if (ruleOv) {
        const QString borderId = QStringLiteral("border");
        const QString tintId = QStringLiteral("opacity-tint");
        if (ruleOv->hasChainOverride) {
            const bool overrideHasCustomPacks =
                std::any_of(ruleOv->chainOverride.cbegin(), ruleOv->chainOverride.cend(),
                            [&borderId, &tintId](const QString& rawId) {
                                const QString trimmed = rawId.trimmed();
                                return !trimmed.isEmpty() && trimmed != borderId && trimmed != tintId;
                            });
            QStringList preservedReserved;
            if (!overrideHasCustomPacks) {
                for (const QString& id : std::as_const(enabledIds)) {
                    if (id == borderId || id == tintId) {
                        preservedReserved.append(id);
                    }
                }
            }
            enabledIds.clear();
            for (const QString& id : std::as_const(preservedReserved)) {
                if (id == borderId) {
                    enabledIds.append(id);
                }
            }
            for (const QString& rawId : std::as_const(ruleOv->chainOverride)) {
                const QString trimmed = rawId.trimmed();
                // Reserved "border" pack is governed solely by SetBorderVisible.
                if (trimmed.isEmpty() || trimmed == borderId || enabledIds.contains(trimmed)) {
                    continue;
                }
                enabledIds.append(trimmed);
            }
            for (const QString& id : std::as_const(preservedReserved)) {
                if (id == tintId && !enabledIds.contains(id)) {
                    enabledIds.append(id);
                }
            }
            for (const QString& rawPackId : std::as_const(ruleOv->chainOverride)) {
                const QString packId = rawPackId.trimmed();
                if (packId.isEmpty() || packId == borderId) {
                    continue;
                }
                QVariantMap merged;
                const QString presetId = ruleOv->chainPresetIds.value(packId);
                if (!presetId.isEmpty()) {
                    const auto presets = m_presetRegistry.presetsFor(PhosphorShaders::ShaderFamily::Surface, packId);
                    for (const PhosphorShaders::ShaderPreset& preset : presets) {
                        if (preset.id == presetId) {
                            merged = preset.params;
                            break;
                        }
                    }
                }
                const QVariantMap delta = ruleOv->chainParams.value(packId).toMap();
                if (!delta.isEmpty()) {
                    merged = PhosphorShaders::overlayPresetDeltas(merged, delta);
                }
                if (!merged.isEmpty()) {
                    allPackParams.insert(packId, merged);
                }
            }
        }

        const bool hasCustomPacks =
            std::any_of(enabledIds.cbegin(), enabledIds.cend(), [&borderId, &tintId](const QString& id) {
                return id != borderId && id != tintId;
            });
        // Easy-mode border and opacity-tint rule overrides run only when no custom surface pack occupies the chain.
        if (!hasCustomPacks) {
            if (ruleOv->borderVisible.has_value()) {
                if (*ruleOv->borderVisible) {
                    if (!styleDrawsBorder && !enabledIds.contains(borderId) && m_registry.hasEffect(borderId)) {
                        enabledIds.prepend(borderId);
                    }
                } else {
                    enabledIds.removeAll(borderId);
                }
            }
            if (enabledIds.contains(borderId)
                && (ruleOv->borderWidth.has_value() || ruleOv->borderRadius.has_value()
                    || ruleOv->borderColorActive.has_value() || ruleOv->borderColorInactive.has_value())) {
                QVariantMap bp = allPackParams.value(borderId).toMap();
                if (ruleOv->borderWidth.has_value()) {
                    bp.insert(QStringLiteral("borderWidth"), std::clamp(*ruleOv->borderWidth, 0, 20));
                }
                if (ruleOv->borderRadius.has_value()) {
                    bp.insert(QStringLiteral("cornerRadius"), std::clamp(*ruleOv->borderRadius, 0, 50));
                }
                if (ruleOv->borderColorActive.has_value() || ruleOv->borderColorInactive.has_value()) {
                    if ((!ruleOv->borderColorActive.has_value() || !ruleOv->borderColorInactive.has_value())
                        && m_registry.hasEffect(borderId)) {
                        // Preserve live theme colors for the un-overridden slot before clearing metadata accent flags.
                        PhosphorSurfaceShaders::resolveThemeParamColors(m_registry.effect(borderId), bp, themeColors);
                    }
                    // Disable host theme/accent overrides so the resolved rule colors win over metadata defaults.
                    bp.insert(QStringLiteral("useSystemAccent"), false);
                    bp.insert(QStringLiteral("useThemeNeutral"), false);
                    bp.insert(QStringLiteral("useWindowAccent"), false);
                }
                const RuleBorderColors colors = ruleBorderColors(*ruleOv);
                if (!colors.active.isEmpty()) {
                    bp.insert(QStringLiteral("activeColor"), colors.active);
                }
                if (!colors.inactive.isEmpty()) {
                    bp.insert(QStringLiteral("inactiveColor"), colors.inactive);
                }
                allPackParams.insert(borderId, bp);
            }

            if (ruleOv->opacityTintVisible.has_value()) {
                if (*ruleOv->opacityTintVisible) {
                    if (!enabledIds.contains(tintId) && m_registry.hasEffect(tintId)) {
                        enabledIds.append(tintId);
                    }
                } else {
                    enabledIds.removeAll(tintId);
                }
            }
            if (enabledIds.contains(tintId) && (ruleOv->tintStrength.has_value() || ruleOv->tintColor.has_value())) {
                QVariantMap tp = allPackParams.value(tintId).toMap();
                if (ruleOv->tintStrength.has_value()) {
                    const double clamped = std::clamp(*ruleOv->tintStrength, 0.0, 1.0);
                    tp.insert(QStringLiteral("tintStrength"), clamped);
                    tp.insert(QStringLiteral("strength"), clamped);
                }
                if (ruleOv->tintColor.has_value()) {
                    const QString resolved = resolveRuleColorToken(*ruleOv->tintColor, themeColors.accent);
                    if (!resolved.isEmpty()) {
                        tp.insert(QStringLiteral("tintColor"), resolved);
                    }
                }
                allPackParams.insert(tintId, tp);
            }
        }
    }

    // Synthesize Tier 1 border and shadow packs from DecorationStyle when no profile or rule sets a chain.
    std::int32_t pendingBuiltinSsdBorderWidth = 0;
    std::int32_t builtinBorderOverWindow = 0;
    if (styleDrawsBorder) {
        const DecorationStyle& style = compositor.decorationStyle();
        // Only the tint of a rule can be in the chain here. It goes over the border and below the shadow.
        const QStringList tintIds = std::exchange(enabledIds, {});
        if (!style.themeSurfaceShaderPack.empty()) {
            const QString pairedId = QString::fromStdString(style.themeSurfaceShaderPack);
            if (m_registry.hasEffect(pairedId) && !enabledIds.contains(pairedId)) {
                enabledIds.append(pairedId);
            }
        }
        const bool isActive = (compositor.activeView() == viewId);
        const bool isTiled = viewTiled(compositor, viewId);
        const bool isUrgent = vh->urgent;
        const WindowBorder windowBorder =
            style.resolvedBorder(vh->borderRule, isTiled, isActive, isMaximized, isUrgent);
        const std::int32_t effBw = windowBorder.width;
        const auto rgbaToHexArgb = [](const std::array<float, 4>& c, float alphaScale = 1.0f) -> QString {
            return QColor::fromRgbF(std::clamp(c[0], 0.0f, 1.0f), std::clamp(c[1], 0.0f, 1.0f),
                                    std::clamp(c[2], 0.0f, 1.0f), std::clamp(c[3] * alphaScale, 0.0f, 1.0f))
                .name(QColor::HexArgb);
        };
        const std::array<std::uint16_t, 4>& effRadii = windowBorder.radii;
        const bool roundBottom = (effRadii[2] > 0 || effRadii[3] > 0);
        const int cornerRad = std::clamp<int>(static_cast<int>(effRadii[0]), 0, 64);

        const QString borderId = QStringLiteral("border");
        const bool borderAllowed = (!ruleOv || !ruleOv->borderVisible.has_value() || *ruleOv->borderVisible);
        const bool willAddBorder =
            borderAllowed && effBw > 0 && m_registry.hasEffect(borderId) && !enabledIds.contains(borderId);

        // Append border before shadow so sequential Tier 2 and snapshot passes keep outer drop shadows intact.
        if (willAddBorder) {
            const bool isDefaultAccentBorder = (std::abs(style.activeBorderColor[0] - (59.0f / 255.0f)) < 0.005f
                                                && std::abs(style.activeBorderColor[1] - (130.0f / 255.0f)) < 0.005f
                                                && std::abs(style.activeBorderColor[2] - (246.0f / 255.0f)) < 0.005f
                                                && style.activeBorderColor[3] >= 0.99f);
            const float floatingAccentAlpha = (!isTiled && isDefaultAccentBorder) ? 0.82f : 1.0f;
            QString activeHex = isUrgent ? rgbaToHexArgb(style.dangerColor)
                                         : rgbaToHexArgb(style.activeBorderColor, floatingAccentAlpha);
            QString inactiveHex = isUrgent ? rgbaToHexArgb(style.dangerColor) : rgbaToHexArgb(style.inactiveFrameColor);
            if (ruleOv && !isUrgent) {
                // A rule can set only the colors. The border of the style then takes them.
                const RuleBorderColors colors = ruleBorderColors(*ruleOv);
                if (!colors.active.isEmpty()) {
                    activeHex = colors.active;
                }
                if (!colors.inactive.isEmpty()) {
                    inactiveHex = colors.inactive;
                }
            }
            QVariantMap bp;
            bp.insert(QStringLiteral("borderWidth"), effBw);
            bp.insert(QStringLiteral("cornerRadius"), cornerRad);
            bp.insert(QStringLiteral("roundBottomCorners"), roundBottom);
            // Half a pixel to each side. A straight edge on a pixel boundary then fills its pixels, and a round
            // corner stays smooth.
            bp.insert(QStringLiteral("edgeSoftness"), 0.5);
            bp.insert(QStringLiteral("activeColor"), activeHex);
            bp.insert(QStringLiteral("inactiveColor"), inactiveHex);
            bp.insert(QStringLiteral("useThemeNeutral"), false);
            bp.insert(QStringLiteral("useSystemAccent"), false);
            bp.insert(QStringLiteral("useWindowAccent"), false);
            enabledIds.append(borderId);
            allPackParams.insert(borderId, bp);
            pendingBuiltinSsdBorderWidth = windowBorder.outside;
            builtinBorderOverWindow = effBw - windowBorder.outside;
        }

        const bool styleHasLayer = !enabledIds.isEmpty();
        enabledIds.append(tintIds);

        const QString shadowId = QStringLiteral("shadow");
        if (style.resolvedShadowEnabled(isTiled, isMaximized) && m_registry.hasEffect(shadowId)
            && !enabledIds.contains(shadowId)) {
            const int shadowCornerRad =
                willAddBorder ? std::clamp<int>(cornerRad > 0 ? cornerRad + effBw : 0, 0, 64) : cornerRad;
            QVariantMap sp;
            sp.insert(QStringLiteral("shadowSize"), std::clamp<int>(style.shadowRadius, 4, 128));
            sp.insert(QStringLiteral("shadowStrength"), 1.0);
            sp.insert(QStringLiteral("shadowColor"), rgbaToHexArgb(style.shadowColor));
            sp.insert(QStringLiteral("offsetX"), std::clamp<int>(style.shadowOffsetX, -12, 12));
            sp.insert(QStringLiteral("offsetY"), std::clamp<int>(style.shadowOffsetY, -12, 12));
            sp.insert(QStringLiteral("cornerRadius"), shadowCornerRad);
            sp.insert(QStringLiteral("roundBottomCorners"), roundBottom);
            sp.insert(QStringLiteral("useThemeTint"), false);
            enabledIds.append(shadowId);
            allPackParams.insert(shadowId, sp);
        }

        outChain.fromBuiltinSsd = styleHasLayer || enabledIds.contains(shadowId);
    }

    if (enabledIds.isEmpty()) {
        return false;
    }

    // Filter out uninstalled packs and hideWhenMaximized packs first, per SurfaceWindowStateResolve contract.
    QStringList survivingIds;
    std::vector<PhosphorSurfaceShaders::SurfaceShaderEffect> survivingEffects;
    std::vector<QVariantMap> survivingParams;
    survivingIds.reserve(enabledIds.size());
    survivingEffects.reserve(static_cast<std::size_t>(enabledIds.size()));
    survivingParams.reserve(static_cast<std::size_t>(enabledIds.size()));

    for (const QString& packId : enabledIds) {
        if (!m_registry.hasEffect(packId)) {
            continue;
        }
        const PhosphorSurfaceShaders::SurfaceShaderEffect eff = m_registry.effect(packId);
        if (!eff.isValid()) {
            continue;
        }
        QVariantMap friendly = allPackParams.value(packId).toMap();
        if (!PhosphorSurfaceShaders::resolveWindowStateParams(eff, friendly, isMaximized, /*squareCorners=*/false)) {
            continue;
        }
        survivingIds.append(packId);
        survivingEffects.push_back(eff);
        survivingParams.push_back(std::move(friendly));
    }
    if (survivingEffects.empty()) {
        return false;
    }

    // Recompute chain-wide silhouette votes on surviving packs.
    QVariantMap survivingParamMap;
    for (std::size_t i = 0; i < survivingEffects.size(); ++i) {
        survivingParamMap.insert(survivingEffects[i].id, survivingParams[i]);
    }
    const QVariant roundBottomVar =
        PhosphorSurfaceShaders::chainRoundBottomCorners(m_registry, survivingIds, survivingParamMap);
    const QVariant squareMaxVar =
        PhosphorSurfaceShaders::chainSquareWhenMaximized(m_registry, survivingIds, survivingParamMap);
    const bool squareCorners = isMaximized && squareMaxVar.isValid() && squareMaxVar.toBool();
    const QString roundBottomKey = PhosphorSurfaceShaders::roundBottomCornersParamId();

    double maxPaddingLogical = 0.0;
    std::uint64_t progHash = 0x9e3779b97f4a7c15ULL;

    for (std::size_t i = 0; i < survivingEffects.size(); ++i) {
        const PhosphorSurfaceShaders::SurfaceShaderEffect& eff = survivingEffects[i];
        QVariantMap friendly = survivingParams[i];
        if (roundBottomVar.isValid()) {
            friendly.insert(roundBottomKey, roundBottomVar);
        }
        if (squareCorners) {
            (void)PhosphorSurfaceShaders::resolveWindowStateParams(eff, friendly, isMaximized, /*squareCorners=*/true);
        }
        PhosphorSurfaceShaders::resolveThemeParamColors(eff, friendly, themeColors);

        const std::uint64_t progId = requestBakePack(eff.id);
        if (progId == 0) {
            continue;
        }
        const std::optional<BakedShaderProgram> baked = m_renderer->shaderBaker().lookup(progId);
        if (!baked || baked->state != ShaderBakeState::Ready) {
            continue;
        }

        if (outChain.fromBuiltinSsd && eff.id == QLatin1StringView("border")) {
            outChain.builtinSsdBorderWidth = pendingBuiltinSsdBorderWidth;
            outChain.builtinBorderCoversWindow = builtinBorderOverWindow > 0;
        }

        const double pad = PhosphorSurfaceShaders::paddingRequest(eff, friendly);
        if (std::isfinite(pad) && pad > maxPaddingLogical) {
            maxPaddingLogical = pad;
        }

        ResolvedStage stage;
        stage.effect = eff;
        stage.friendlyParams = std::move(friendly);
        stage.params = translateParams(stage.effect, stage.friendlyParams);
        ++m_paramTranslationCount;
        // A theme can also bring the pack `border`. It has a size of its own.
        const bool isStyleBorder = pendingBuiltinSsdBorderWidth + builtinBorderOverWindow > 0;
        if (isStyleBorder && eff.id == QLatin1StringView("border")) {
            stage.styleBorder.widthSlot = scalarParamSlot(eff, QLatin1StringView("borderWidth"));
            stage.styleBorder.radiusSlot = scalarParamSlot(eff, QLatin1StringView("cornerRadius"));
            stage.styleBorder.outside = pendingBuiltinSsdBorderWidth;
            stage.styleBorder.over = builtinBorderOverWindow;
            stage.styleBorder.radius = stage.friendlyParams.value(QStringLiteral("cornerRadius")).toInt();
        }
        if (!stage.effect.textures.isEmpty()) {
            const QDir effectDir(stage.effect.sourceDir);
            const std::size_t limit =
                std::min<std::size_t>(static_cast<std::size_t>(stage.effect.textures.size()), stage.textures.size());
            for (std::size_t i = 0; i < limit; ++i) {
                const auto& slot = stage.effect.textures[static_cast<qsizetype>(i)];
                if (!slot.path.isEmpty()) {
                    stage.textures[i].set(effectDir.filePath(slot.path),
                                          slot.wrap.isEmpty() ? QStringLiteral("clamp") : slot.wrap);
                }
            }
        }
        stage.programId = progId;
        stage.programGeneration = baked->generation;
        if (!vh->floating && isSharedKawaseBackdropPack(eff)) {
            const std::uint64_t sharedProgId = requestBakeSharedBackdropPack(eff.id);
            if (sharedProgId != 0) {
                if (const std::optional<BakedShaderProgram> sharedBaked =
                        m_renderer->shaderBaker().lookup(sharedProgId);
                    sharedBaked && sharedBaked->state == ShaderBakeState::Ready) {
                    stage.sharedBackdropProgramId = sharedProgId;
                    stage.sharedBackdropProgramGeneration = sharedBaked->generation;
                    stage.useSharedBlurredBackdrop = true;
                    double blurRadiusLogical = 24.0;
                    for (const auto& param : eff.parameters) {
                        if (param.id == QLatin1StringView("blurRadius")) {
                            bool defOk = false;
                            const double defVal = param.defaultValue.toDouble(&defOk);
                            if (defOk && std::isfinite(defVal)) {
                                blurRadiusLogical = defVal;
                            }
                            break;
                        }
                    }
                    if (const auto pit = stage.friendlyParams.constFind(QStringLiteral("blurRadius"));
                        pit != stage.friendlyParams.constEnd()) {
                        bool radiusOk = false;
                        const double rawRadius = pit.value().toDouble(&radiusOk);
                        if (radiusOk && std::isfinite(rawRadius)) {
                            blurRadiusLogical = rawRadius;
                        }
                    }
                    stage.requestedBlurRadiusLogical = std::clamp(blurRadiusLogical, 2.0, 64.0);
                }
            }
        }
        stage.isStaticCacheable =
            !eff.animated && !eff.audio && !eff.bufferFeedback && !(eff.needsBackdrop && vh->floating);

        outChain.anyAnimated = outChain.anyAnimated || eff.animated;
        outChain.anyNeedsBackdrop = outChain.anyNeedsBackdrop || eff.needsBackdrop;
        outChain.anyAudio = outChain.anyAudio || eff.audio;
        progHash = mixSurfaceHash64(progHash, progId);
        progHash = mixSurfaceHash64(progHash, baked->generation);
        if (stage.useSharedBlurredBackdrop) {
            progHash = mixSurfaceHash64(progHash, stage.sharedBackdropProgramId);
            progHash = mixSurfaceHash64(progHash, stage.sharedBackdropProgramGeneration);
        }
        outChain.stages.push_back(std::move(stage));
    }

    if (outChain.stages.empty()) {
        return false;
    }

    outChain.paddingLogical =
        std::clamp<std::int32_t>(static_cast<std::int32_t>(std::ceil(std::max(0.0, maxPaddingLogical))), 0,
                                 PhosphorSurfaceShaders::kMaxDecorationOuterPaddingPx);
    outChain.programsHash = progHash;

    int prefix = 0;
    for (const ResolvedStage& st : outChain.stages) {
        if (!st.isStaticCacheable) {
            break;
        }
        ++prefix;
    }
    outChain.leadingStaticCount = prefix;
    return true;
}

SurfaceDecorationController::ChainCacheKey
SurfaceDecorationController::buildChainCacheKey(const Compositor& compositor, ViewId viewId, const ResolvedChain& chain,
                                                const RectI& canvasPx, const RectI& framePx, const RectI& outputLogical,
                                                double effScale, std::uint64_t staticBackdropRev) const noexcept
{
    const ViewHot* const vh = compositor.views().hot(viewId);
    const int leadingStatic = chain.leadingStaticCount;
    const bool isActive = (compositor.activeView() == viewId);
    const float focusVal = vh ? std::clamp(vh->focusFadeActive ? vh->focusFade : (isActive ? 1.0f : 0.0f), 0.0f, 1.0f)
                              : (isActive ? 1.0f : 0.0f);

    bool prefixUsesBackdrop = false;
    for (int s = 0; s < leadingStatic && s < static_cast<int>(chain.stages.size()); ++s) {
        if (chain.stages[static_cast<std::size_t>(s)].effect.needsBackdrop) {
            prefixUsesBackdrop = true;
            break;
        }
    }

    // At a fractional scale, the parts of a window can round to other pixels after a move.
    const auto phaseOf = [effScale](std::int64_t logical) {
        const double px = static_cast<double>(logical) * effScale;
        return static_cast<std::int32_t>(std::lround((px - std::floor(px)) * 1000.0)) % 1000;
    };

    // Left of the output or above it, a half rounds to the other side, so the picture is for that place only.
    const bool isWholeScale = std::abs(effScale - std::round(effScale)) < 1e-6;
    const auto needsPlace = [prefixUsesBackdrop, isWholeScale](std::int32_t px) {
        return prefixUsesBackdrop || (px < 0 && !isWholeScale);
    };

    ChainCacheKey key;
    key.phaseX = vh ? phaseOf(std::int64_t{vh->geometry.x} - outputLogical.x) : 0;
    key.phaseY = vh ? phaseOf(std::int64_t{vh->geometry.y} - outputLogical.y) : 0;
    key.canvasPxW = canvasPx.width;
    key.canvasPxH = canvasPx.height;
    key.canvasPosX = needsPlace(canvasPx.x) ? canvasPx.x : 0;
    key.canvasPosY = needsPlace(canvasPx.y) ? canvasPx.y : 0;
    key.frameOffsetX = framePx.x - canvasPx.x;
    key.frameOffsetY = framePx.y - canvasPx.y;
    key.framePxW = framePx.width;
    key.framePxH = framePx.height;
    key.scaleMilli = static_cast<std::int32_t>(std::lround(effScale * 1000.0));
    key.contentSerial = computeViewContentFingerprint(compositor, viewId);
    key.titlebarRevision = vh ? vh->titlebarCacheRevision : 0;
    key.iconRevision = vh ? vh->iconRevision : 0;
    key.titlebarTextureId = vh ? vh->titlebarTextureId : 0;
    key.frameTextureId = vh ? vh->frameTextureId : 0;
    key.configRevision = m_configRevision;
    key.staticBackdropRevision = prefixUsesBackdrop ? staticBackdropRev : 0;
    key.programsHash = chain.programsHash;
    key.focusFadeByte = static_cast<std::uint8_t>(std::lround(focusVal * 255.0f));
    key.opacityByte = static_cast<std::uint8_t>(std::lround(std::clamp(vh ? vh->opacity : 1.0f, 0.0f, 1.0f) * 255.0f));
    key.isMaximized = compositor.isViewMaximized(viewId) || compositor.isViewFullscreen(viewId);
    key.isTiled = viewTiled(compositor, viewId);
    key.isUrgent = vh && vh->urgent;
    key.prefixCount = leadingStatic;
    return key;
}

void SurfaceDecorationController::bindPackUserTextures(const ResolvedStage& stage, CustomShaderDrawData& outData)
{
    if (!m_renderer) {
        return;
    }
    for (std::size_t i = 0; i < stage.textures.size(); ++i) {
        const PackTextureRef& ref = stage.textures[i];
        if (ref.path.isEmpty()) {
            continue;
        }
        const std::uint64_t handle = acquirePackTexture(m_renderer->userTextureCache(), m_cachedTextureHandles,
                                                        ref.cacheKey, ref.path, ref.wrap);
        if (handle != 0) {
            // Slot 0 is uTexture0 (the captured surface); pack metadata textures bind to uTexture1..3 (slots 1..3).
            outData.userTextureHandles[i + 1] = handle;
            outData.userTextureIsCached[i + 1] = true;
        }
    }
}

void SurfaceDecorationController::populateStageCustomDraw(const Compositor& compositor, ViewId viewId,
                                                          const ResolvedStage& stage, std::size_t stageIndex,
                                                          const RectI& canvasPx, const RectI& framePx,
                                                          const OutputFramePlan& outputPlan, double timeSec,
                                                          float timeDeltaSec, std::int32_t frameNum,
                                                          CustomShaderDrawData& outData)
{
    const ViewHot* const vh = compositor.views().hot(viewId);
    const double effScale = (std::isfinite(outputPlan.scale) && outputPlan.scale > 0.01) ? outputPlan.scale : 1.0;
    const bool isActive = (compositor.activeView() == viewId);
    const float focusVal = vh ? std::clamp(vh->focusFadeActive ? vh->focusFade : (isActive ? 1.0f : 0.0f), 0.0f, 1.0f)
                              : (isActive ? 1.0f : 0.0f);

    outData.uniformProfile = CustomShaderUniformProfile::Surface;
    outData.programId = stage.programId;
    outData.programGeneration = stage.programGeneration;
    outData.instanceKey =
        mixSurfaceHash64(mixSurfaceHash64(mixSurfaceHash64(static_cast<std::uint64_t>(viewId.raw),
                                                           static_cast<std::uint64_t>(outputPlan.output.raw)),
                                          stage.programId),
                         static_cast<std::uint64_t>(stageIndex) + 1ULL);
    outData.gridSubdivisions = 1;
    outData.fboExtent = CustomShaderFboExtent::Anchor;
    outData.resolution = {static_cast<float>(std::max<std::int32_t>(1, canvasPx.width)),
                          static_cast<float>(std::max<std::int32_t>(1, canvasPx.height))};
    outData.surfaceScale = static_cast<float>(effScale);
    outData.surfaceFrameTopLeft = {static_cast<float>(framePx.x - canvasPx.x),
                                   static_cast<float>(framePx.y - canvasPx.y)};
    outData.surfaceFrameSize = {static_cast<float>(std::max<std::int32_t>(1, framePx.width)),
                                static_cast<float>(std::max<std::int32_t>(1, framePx.height))};
    outData.surfaceOpacity = 1.0f;
    outData.surfaceFocused = isActive;
    outData.surfaceFocusedAmount = focusVal;
    outData.time = static_cast<float>(timeSec);
    outData.timeDelta = timeDeltaSec;
    outData.frame = frameNum;
    outData.needsAudio = stage.effect.audio;
    outData.needsBackdrop = stage.effect.needsBackdrop;
    outData.usesHighlights = stage.effect.usesHighlights;

    // Populate cursor position in canvas-local device pixels (or off-surface sentinel (-1, -1)).
    const RectI outLogical = surfaceOutputLogicalBounds(compositor, outputPlan.output, outputPlan);
    const double ptrOutPxX = (compositor.input().pointerX() - static_cast<double>(outLogical.x)) * effScale;
    const double ptrOutPxY = (compositor.input().pointerY() - static_cast<double>(outLogical.y)) * effScale;
    const double localX = ptrOutPxX - static_cast<double>(canvasPx.x);
    const double localY = ptrOutPxY - static_cast<double>(canvasPx.y);
    if (localX >= 0.0 && localY >= 0.0 && localX <= static_cast<double>(canvasPx.width)
        && localY <= static_cast<double>(canvasPx.height)) {
        outData.mouse = {
            static_cast<float>(localX),
            static_cast<float>(localY),
            static_cast<float>(localX / static_cast<double>(std::max<std::int32_t>(1, canvasPx.width))),
            static_cast<float>(localY / static_cast<double>(std::max<std::int32_t>(1, canvasPx.height))),
        };
    } else {
        outData.mouse = {-1.0f, -1.0f, -1.0f, -1.0f};
    }

    if (stage.effect.isMultipass && !stage.effect.bufferShaderPaths.isEmpty()) {
        const int count = std::min<int>(static_cast<int>(stage.effect.bufferShaderPaths.size()),
                                        PhosphorSurfaceShaders::SurfaceShaderEffect::kMaxBufferPasses);
        outData.bufferCount = static_cast<std::uint8_t>(count);
        outData.bufferFeedback = stage.effect.bufferFeedback;
        outData.halfFloatBuffers = stage.effect.halfFloatBuffers;
        const double minS = static_cast<double>(PhosphorSurfaceShaders::SurfaceShaderEffect::kMinBufferScale);
        const double maxS = static_cast<double>(PhosphorSurfaceShaders::SurfaceShaderEffect::kMaxBufferScale);
        outData.bufferScale = static_cast<float>(
            std::clamp(static_cast<double>(stage.effect.bufferScale) * m_policy.blurScaleMultiplier, minS, maxS));
        if (!stage.effect.bufferScales.isEmpty()) {
            const int scCount = std::min<int>(static_cast<int>(stage.effect.bufferScales.size()), 8);
            outData.bufferScaleCount = static_cast<std::uint8_t>(scCount);
            for (int s = 0; s < scCount; ++s) {
                outData.bufferScales[static_cast<std::size_t>(s)] = static_cast<float>(std::clamp(
                    static_cast<double>(stage.effect.bufferScales[s]) * m_policy.blurScaleMultiplier, minS, maxS));
            }
        }
    }

    stage.params.applyTo(outData);
    if (stage.styleBorder.widthSlot >= 0) {
        // The band and the round corner of the window fill whole pixels, and the pack scales its parameters.
        const auto put = [&outData, effScale](int slot, std::int32_t px) {
            if (slot >= 0) {
                outData.customParams[static_cast<std::size_t>(slot / 4)][static_cast<std::size_t>(slot % 4)] =
                    static_cast<float>(px / effScale);
            }
        };
        put(stage.styleBorder.widthSlot, stage.styleBorder.widthPx(effScale));
        put(stage.styleBorder.radiusSlot, stage.styleBorder.radiusPx(effScale));
    }
    bindPackUserTextures(stage, outData);
}

bool SurfaceDecorationController::hasWideStaticBackdrop(const Compositor& compositor, OutputId outputId)
{
    WideBackdrop& known = m_wideBackdrops[outputId];
    if (known.revision != compositor.staticBackdropRevision()) {
        std::erase_if(m_wideBackdrops, [&](const auto& entry) {
            return entry.first != outputId && !compositor.outputs().hot(entry.first);
        });
        known.revision = compositor.staticBackdropRevision();
        known.isWide = compositor.hasWideStaticBackdrop(outputId);
    }
    return known.isWide;
}

bool SurfaceDecorationController::ensureChainCacheTexture(CachedChainEntry& entry, const QSize& pixelSize,
                                                          const std::optional<ColorImageDescription>& colors)
{
    if (!m_renderer || !m_renderer->isInitialized() || !m_renderer->device() || !m_renderer->device()->rhi()) {
        return false;
    }
    if (pixelSize.width() <= 0 || pixelSize.height() <= 0) {
        return false;
    }
    if (entry.texture && entry.externalId != 0 && entry.texture->pixelSize() == pixelSize
        && entry.key.colors == colors) {
        return true;
    }
    releaseChainCacheEntry(entry, /*deferDestroy=*/true);

    QRhi* const rhi = m_renderer->device()->rhi();
    entry.texture.reset(rhi->newTexture(colors ? QRhiTexture::RGBA16F : QRhiTexture::RGBA8, pixelSize, 1,
                                        QRhiTexture::UsedAsTransferSource));
    if (!entry.texture || !entry.texture->create()) {
        entry.texture.reset();
        return false;
    }
    entry.externalId = m_renderer->registerExternalTexture(entry.texture.get(), rhi->isYUpInFramebuffer(), colors);
    if (entry.externalId == 0) {
        entry.texture.reset();
        return false;
    }
    entry.expectedCopySerialAfter = 0;
    entry.valid = false;
    return true;
}

void SurfaceDecorationController::releaseChainCacheEntry(CachedChainEntry& entry, bool deferDestroy)
{
    if (m_renderer && entry.externalId != 0) {
        m_renderer->unregisterExternalTexture(entry.externalId);
    }
    entry.externalId = 0;
    if (entry.texture) {
        if (deferDestroy && m_renderer && m_renderer->device()) {
            m_renderer->device()->deferredDestroy().enqueue(std::move(entry.texture), m_renderer->frameSerial());
        } else {
            entry.texture.reset();
        }
    }
    entry.expectedCopySerialAfter = 0;
    entry.valid = false;
}

void SurfaceDecorationController::releaseChainCacheForViewOutput(ViewId viewId, OutputId outputId, bool deferDestroy)
{
    const ChainCacheMapKey key{viewId, outputId};
    if (auto it = m_chainCaches.find(key); it != m_chainCaches.end()) {
        releaseChainCacheEntry(it->second, deferDestroy);
        m_chainCaches.erase(it);
    }
}

void SurfaceDecorationController::releaseAllChainCaches(bool deferDestroy)
{
    for (auto& [key, entry] : m_chainCaches) {
        releaseChainCacheEntry(entry, deferDestroy);
    }
    m_chainCaches.clear();
}

RectI SurfaceDecorationController::expandBuiltInSsdFrame(const RectI& baseFrameLogical,
                                                         const ResolvedChain& chain) noexcept
{
    if (baseFrameLogical.isEmpty()) {
        return baseFrameLogical;
    }
    const std::int32_t ssdBw = chain.fromBuiltinSsd ? std::max<std::int32_t>(0, chain.builtinSsdBorderWidth) : 0;
    if (ssdBw == 0) {
        return baseFrameLogical;
    }
    return RectI{baseFrameLogical.x - ssdBw, baseFrameLogical.y - ssdBw, baseFrameLogical.width + 2 * ssdBw,
                 baseFrameLogical.height + 2 * ssdBw};
}

std::int32_t SurfaceDecorationController::bandOutsidePx(std::int32_t widthLogical, double scale) noexcept
{
    return widthLogical > 0 ? std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(widthLogical * scale)))
                            : 0;
}

bool SurfaceDecorationController::isOpaqueBorderStage(const ResolvedStage& stage)
{
    if (stage.effect.id != QLatin1StringView("border")) {
        return false;
    }
    const auto colorAlpha = [&stage](const QString& key) -> double {
        const QVariant v = stage.friendlyParams.value(key);
        if (!v.isValid()) {
            return 1.0;
        }
        const QColor c = v.canConvert<QColor>() ? v.value<QColor>() : QColor(v.toString());
        return c.isValid() ? c.alphaF() : 1.0;
    };
    return colorAlpha(QStringLiteral("activeColor")) >= 0.995 && colorAlpha(QStringLiteral("inactiveColor")) >= 0.995;
}

std::int32_t SurfaceDecorationController::windowBelowBandPx(const ResolvedChain& chain, double scale)
{
    if (!chain.fromBuiltinSsd || chain.builtinBorderCoversWindow) {
        return 0;
    }
    for (const ResolvedStage& stage : chain.stages) {
        if (stage.styleBorder.widthSlot >= 0 && isOpaqueBorderStage(stage)) {
            // Not farther than a thin band, or the window shows at its outer edge.
            return std::min(stage.styleBorder.widthPx(scale) + 1, 3 + stage.styleBorder.radiusPx(scale) / 20);
        }
    }
    return 0;
}

void SurfaceDecorationController::putCornersBelowBand(QuadDrawItem& item, const ResolvedChain& chain,
                                                      const RectI& framePx, std::int32_t belowBandPx, double scale)
{
    if (belowBandPx <= 0) {
        return;
    }
    const std::int32_t bandPx = bandOutsidePx(chain.builtinSsdBorderWidth, scale);
    const std::int32_t left = framePx.x + bandPx;
    const std::int32_t right = framePx.x + framePx.width - bandPx;
    // The shader draws no larger radius than half of a small window.
    const std::int32_t largestPx = std::max(0, std::min(framePx.width, framePx.height) / 2 - bandPx);
    // The blur can be a part of the window, and it has the corners of the window as a box.
    const bool hasBox = item.op == DrawOpKind::BlurBackdrop && item.cutoutPixels.width > 0;
    const RectI& rect = hasBox ? item.cutoutPixels : item.dstPixels;
    std::array<std::uint16_t, 4>& radiiPx = hasBox ? item.cutoutCornerRadiiPx : item.cornerRadiiPx;
    // Only a corner of the window. A button of the title bar has round corners too.
    const bool isAtLeft = rect.x == left;
    const bool isAtRight = rect.right64() == right;
    const std::array<bool, 4> meetsBand{isAtLeft, isAtRight, isAtRight, isAtLeft};
    for (std::size_t c = 0; c < 4; ++c) {
        if (meetsBand[c]) {
            const std::int32_t drawnPx = std::min(static_cast<std::int32_t>(radiiPx[c]), largestPx);
            radiiPx[c] = static_cast<std::uint16_t>(std::max(drawnPx - belowBandPx, 0));
        }
    }
}

SurfaceDecorationController::ChainPixels
SurfaceDecorationController::chainPixels(const ResolvedChain& chain, const RectI& baseFrameLogical,
                                         const RectI& canvasLogical, const RectI& outputLogical, double scale) noexcept
{
    ChainPixels pixels;
    pixels.frame = logicalToOutputPixelsUnclamped(baseFrameLogical, outputLogical, scale);
    if (chain.fromBuiltinSsd && !pixels.frame.isEmpty()) {
        const std::int32_t bandPx = bandOutsidePx(chain.builtinSsdBorderWidth, scale);
        pixels.frame = RectI{pixels.frame.x - bandPx, pixels.frame.y - bandPx, pixels.frame.width + 2 * bandPx,
                             pixels.frame.height + 2 * bandPx};
    }
    pixels.canvas = logicalToOutputPixelsUnclamped(canvasLogical, outputLogical, scale).united(pixels.frame);
    return pixels;
}

void SurfaceDecorationController::tickViewClock(ViewId viewId, std::uint64_t nowNs, bool shouldPause,
                                                double& outTimeSec, float& outDeltaSec, std::int32_t& outFrameNum)
{
    ViewAnimClock& clock = m_viewClocks[viewId];
    if (!clock.initialized) {
        clock.initialized = true;
        clock.accumSec = 0.0;
        clock.lastTickNs = nowNs;
        clock.frameCount = 0;
        clock.paused = shouldPause;
        outTimeSec = 0.0;
        outDeltaSec = 0.0f;
        outFrameNum = 0;
        return;
    }

    clock.paused = shouldPause;
    if (shouldPause) {
        clock.lastTickNs = nowNs;
        clock.lastDeltaSec = 0.0f;
        outTimeSec = clock.accumSec;
        outDeltaSec = 0.0f;
        outFrameNum = clock.frameCount;
        return;
    }

    // A second plan, or a second output, at the same time shows the same step.
    if (nowNs > clock.lastTickNs) {
        const double dt = std::clamp(static_cast<double>(nowNs - clock.lastTickNs) * 1.0e-9, 0.0, 0.25);
        clock.lastTickNs = nowNs;
        clock.lastDeltaSec = static_cast<float>(dt);
        clock.accumSec += dt;
        ++clock.frameCount;
    }
    outTimeSec = clock.accumSec;
    outDeltaSec = clock.lastDeltaSec;
    outFrameNum = clock.frameCount;
}

std::size_t SurfaceDecorationController::pausedTimeViewCount() const noexcept
{
    std::size_t count = 0;
    for (const auto& [vid, clock] : m_viewClocks) {
        if (clock.initialized && clock.paused) {
            ++count;
        }
    }
    return count;
}

bool SurfaceDecorationController::isViewTimePaused(ViewId viewId) const noexcept
{
    const auto it = m_viewClocks.find(viewId);
    return it != m_viewClocks.end() && it->second.initialized && it->second.paused;
}

double SurfaceDecorationController::viewTimeSeconds(ViewId viewId) const noexcept
{
    const auto it = m_viewClocks.find(viewId);
    return (it != m_viewClocks.end() && it->second.initialized) ? it->second.accumSec : 0.0;
}

void SurfaceDecorationController::preFrameSync(std::uint32_t /*timestampMs*/)
{
    PHOSPHOR_ZONE_SCOPED_N("SurfaceDecorationController::preFrameSync");
    if (!m_compositor || !m_renderer) {
        return;
    }
    const std::uint64_t nowNs = m_compositor->currentMonotonicNs();
    m_frameNs = nowNs;
    if (m_lastActivityNs == 0) {
        m_lastActivityNs = nowNs;
    }

    // Track pointer motion, focus changes, and client commits as user activity BEFORE evaluating idle pause.
    if (std::abs(m_compositor->input().pointerX() - m_lastPointerX) > 1.0e-3
        || std::abs(m_compositor->input().pointerY() - m_lastPointerY) > 1.0e-3) {
        m_lastPointerX = m_compositor->input().pointerX();
        m_lastPointerY = m_compositor->input().pointerY();
        notifyActivity(nowNs);
    }
    if (m_compositor->activeView() != m_lastActiveView) {
        m_lastActiveView = m_compositor->activeView();
        notifyActivity(nowNs);
    }
    // Ask the placement engine once for each view in this tick. The answer costs string work there,
    // and the chrome cache and both cache keys read it several times for each frame.
    // Update the entries in place, so a tick with the same views allocates no map node.
    std::erase_if(m_tickTiled, [this](const auto& entry) {
        const ViewHot* const vh = m_compositor->views().hot(entry.first);
        return !vh || !vh->mapped;
    });
    for (const ViewId vid : m_compositor->views().ids()) {
        const ViewHot* const vh = m_compositor->views().hot(vid);
        if (!vh || !vh->mapped) {
            continue;
        }
        m_tickTiled.insert_or_assign(vid, m_compositor->isViewTiled(vid));
        const std::uint64_t fp = computeViewContentFingerprint(*m_compositor, vid);
        auto [sit, inserted] = m_lastSeenContentSerials.try_emplace(vid, fp);
        if (!inserted && sit->second != fp) {
            sit->second = fp;
            notifyActivity(nowNs);
        }
    }

    // Prune chain caches and animation clocks for destroyed/unmapped views or removed outputs,
    // damaging any previously padded outer halo area so unmapped windows leave no stale glow/shadow.
    std::vector<ChainCacheMapKey> staleCacheKeys;
    for (const auto& [mapKey, entry] : m_chainCaches) {
        const ViewHot* const vh = m_compositor->views().hot(mapKey.viewId);
        const OutputHot* const oh = m_compositor->outputs().hot(mapKey.outputId);
        if (!vh || !vh->mapped || !oh || !oh->enabled) {
            staleCacheKeys.push_back(mapKey);
        }
    }
    for (const ChainCacheMapKey& mapKey : staleCacheKeys) {
        if (auto it = m_chainCaches.find(mapKey); it != m_chainCaches.end()) {
            releaseChainCacheEntry(it->second, /*deferDestroy=*/true);
            m_chainCaches.erase(it);
        }
    }
    for (auto it = m_lastPaddedCanvasByView.begin(); it != m_lastPaddedCanvasByView.end();) {
        const ViewHot* const vh = m_compositor->views().hot(it->first);
        if (!vh || !vh->mapped) {
            if (!it->second.isEmpty()) {
                m_compositor->damageGlobalRect(it->second);
            }
            it = m_lastPaddedCanvasByView.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = m_viewClocks.begin(); it != m_viewClocks.end();) {
        if (!m_compositor->views().alive(it->first)) {
            it = m_viewClocks.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = m_lastSeenContentSerials.begin(); it != m_lastSeenContentSerials.end();) {
        if (!m_compositor->views().alive(it->first)) {
            it = m_lastSeenContentSerials.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = m_lastViewLiftTier.begin(); it != m_lastViewLiftTier.end();) {
        if (!m_compositor->views().alive(it->first)) {
            it = m_lastViewLiftTier.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = m_resolvedChains.begin(); it != m_resolvedChains.end();) {
        if (!m_compositor->views().alive(it->first)) {
            it = m_resolvedChains.erase(it);
        } else {
            ++it;
        }
    }

    // A view can take another path of the profile tree, for example when it starts to float.
    syncBorderRules();

    // 1. Synchronize cached SSD titlebar & chips-mode tab indicator textures before visibility/damage planning.
    m_chromeCache.sync(*m_compositor, *m_renderer, &m_tickTiled);

    // 2. Schedule damage for active, unpaused animated surface packs (evaluated AFTER content-serial wake check).
    const bool reducedMotionPaused = m_policy.reducedMotion || m_compositor->isReducedMotion();
    const bool idlePaused = m_policy.pauseWhenIdle && m_policy.idleTimeoutMs > 0 && nowNs > m_lastActivityNs
        && (nowNs - m_lastActivityNs) >= (m_policy.idleTimeoutMs * 1'000'000ULL);

    for (const ViewId vid : m_compositor->views().ids()) {
        const ViewHot* const vh = m_compositor->views().hot(vid);
        if (!vh || !vh->mapped) {
            continue;
        }
        const ResolvedChain* const chainPtr = cachedViewChain(*m_compositor, vid);
        if (!chainPtr || !chainPtr->anyAnimated) {
            continue;
        }
        const ResolvedChain& chain = *chainPtr;
        const SurfaceHot* const sh = vh->surface.isValid() ? m_compositor->surfaces().hot(vh->surface) : nullptr;
        const bool surfaceVisible = (!sh || sh->committed.visible);
        const bool isOccludedOrHidden = m_policy.pauseWhenOccluded
            && (vh->minimized || vh->shaded || !m_compositor->isViewVisibleOnActiveWorkspace(vid) || !surfaceVisible);
        const bool unfocusedPaused = m_policy.animateFocusedOnly && m_compositor->activeView() != vid;
        const bool pauseNow = reducedMotionPaused || idlePaused || isOccludedOrHidden || unfocusedPaused;
        if (pauseNow) {
            double t = 0.0;
            float dt = 0.0f;
            std::int32_t f = 0;
            tickViewClock(vid, nowNs, /*shouldPause=*/true, t, dt, f);
            continue;
        }
        const RectI frameLogical = expandBuiltInSsdFrame(viewFrameLogical(*m_compositor, vid), chain);
        if (!frameLogical.isEmpty()) {
            const std::int32_t pad = chain.paddingLogical;
            RectI damageRect{frameLogical.x - pad, frameLogical.y - pad, frameLogical.width + 2 * pad,
                             frameLogical.height + 2 * pad};
            if (const Transform3DState* const tr3d = m_compositor->activeTransform3DForView(vid);
                tr3d && !tr3d->isIdentity() && !vh->geometry.isEmpty()) {
                const RectI projected = tr3d->projectedBounds(vh->geometry, damageRect);
                if (!projected.isEmpty()) {
                    damageRect = projected;
                }
            }
            m_compositor->damageGlobalRect(damageRect);
        }
    }
}

void SurfaceDecorationController::augmentFramePlan(const Compositor& compositor, FramePlan& framePlan,
                                                   OutputFramePlan& outputPlan)
{
    PHOSPHOR_ZONE_SCOPED_N("SurfaceDecorationController::augmentFramePlan");
    if (!m_renderer || !m_renderer->isInitialized() || outputPlan.draws.empty()) {
        return;
    }

    // Build fast NodeId -> ViewId lookup for all view root nodes.
    // The containers of this call live in the frame arena of the plan, so a frame takes no heap memory for them.
    std::pmr::memory_resource* const frameMemory = outputPlan.draws.get_allocator().resource();
    std::pmr::unordered_map<NodeId, ViewId> rootNodeToView(frameMemory);
    const auto viewIds = compositor.views().ids();
    rootNodeToView.reserve(viewIds.size());
    for (const ViewId vid : viewIds) {
        if (const ViewHot* const vh = compositor.views().hot(vid); vh && vh->mapped && vh->viewRootNode.isValid()) {
            rootNodeToView.emplace(vh->viewRootNode, vid);
        }
    }
    if (rootNodeToView.empty()) {
        return;
    }

    auto ownerViewForNode = [&](NodeId nid) -> ViewId {
        NodeId cur = nid;
        for (int depth = 0; depth < 32 && cur.isValid(); ++depth) {
            if (isPopupContainerNode(compositor, cur)) {
                return ViewId{};
            }
            if (const auto it = rootNodeToView.find(cur); it != rootNodeToView.end()) {
                return it->second;
            }
            const NodeHot* const nh = compositor.scene().hot(cur);
            if (!nh) {
                break;
            }
            cur = nh->parent;
        }
        return ViewId{};
    };

    // Group output draws by owning view (preserving exact back-to-front draw indices).
    struct ViewDrawGroup
    {
        explicit ViewDrawGroup(std::pmr::memory_resource* memory)
            : drawIndices(memory)
        {
        }

        ViewId viewId;
        std::size_t firstDrawIdx = 0;
        std::size_t lastDrawIdx = 0;
        std::pmr::vector<std::size_t> drawIndices;
        const ResolvedChain* chain = nullptr; ///< Owned by m_resolvedChains
        RectI frameLogical;
        RectI canvasLogical;
        RectI framePx;
        RectI canvasPx;
        RectI windowPx; ///< The window with its title bar, without the border of the style
        ChainMotion motion = ChainMotion::None;
    };

    std::pmr::unordered_map<ViewId, std::size_t> viewToGroupIdx(frameMemory);
    std::pmr::vector<ViewDrawGroup> groups(frameMemory);
    // The arena only grows, so a container that regrows leaves its old block behind. Size them once.
    viewToGroupIdx.reserve(viewIds.size());
    groups.reserve(viewIds.size());
    std::pmr::vector<ViewId> tier0Views(frameMemory);
    const RectI outLogical = surfaceOutputLogicalBounds(compositor, outputPlan.output, outputPlan);
    const double effScale = (std::isfinite(outputPlan.scale) && outputPlan.scale > 0.01) ? outputPlan.scale : 1.0;

    for (std::size_t i = 0; i < outputPlan.draws.size(); ++i) {
        const QuadDrawItem& item = outputPlan.draws[i];
        if (!item.node.isValid() || isCustomShaderDrawOp(item.op)
            || isPopupOrOverrideRedirectSurface(compositor, item.surface)) {
            continue;
        }
        const ViewId vid = ownerViewForNode(item.node);
        if (!vid.isValid()) {
            continue;
        }
        if (auto it = viewToGroupIdx.find(vid); it != viewToGroupIdx.end()) {
            ViewDrawGroup& grp = groups[it->second];
            grp.lastDrawIdx = i;
            grp.drawIndices.push_back(i);
            continue;
        }
        // The cache owns the chain. The pointer holds for this call: nothing below resolves this view again.
        const ResolvedChain* const chainPtr = cachedViewChain(compositor, vid);
        if (!chainPtr) {
            if (std::find(tier0Views.begin(), tier0Views.end(), vid) == tier0Views.end()) {
                tier0Views.push_back(vid);
            }
            continue;
        }
        const ResolvedChain& chain = *chainPtr;
        RectI baseFrameLogical = viewFrameLogical(compositor, vid);
        if (baseFrameLogical.isEmpty()) {
            continue;
        }
        const ChainMotion motion = chainMotion(*m_renderer, compositor, outputPlan.output, vid);
        if (motion == ChainMotion::BuiltIn) {
            baseFrameLogical = shownFrameLogical(compositor, vid, baseFrameLogical);
            if (baseFrameLogical.isEmpty()) {
                continue;
            }
        }
        const std::int32_t ssdBw = chain.fromBuiltinSsd ? std::max<std::int32_t>(0, chain.builtinSsdBorderWidth) : 0;
        const RectI frameLogical = expandBuiltInSsdFrame(baseFrameLogical, chain);
        const std::int32_t pad = chain.paddingLogical;
        const RectI canvasLogical{frameLogical.x - pad, frameLogical.y - pad, frameLogical.width + 2 * pad,
                                  frameLogical.height + 2 * pad};
        const auto [framePx, canvasPx] = chainPixels(chain, baseFrameLogical, canvasLogical, outLogical, effScale);
        if (canvasPx.width <= 0 || canvasPx.height <= 0 || framePx.width <= 0 || framePx.height <= 0) {
            continue;
        }

        if (motion == ChainMotion::None && (pad > 0 || ssdBw > 0)) {
            m_lastPaddedCanvasByView[vid] = canvasLogical;
        } else {
            m_lastPaddedCanvasByView.erase(vid);
        }

        ViewDrawGroup grp(frameMemory);
        grp.viewId = vid;
        grp.firstDrawIdx = i;
        grp.lastDrawIdx = i;
        grp.drawIndices.push_back(i);
        grp.chain = chainPtr;
        grp.frameLogical = frameLogical;
        grp.canvasLogical = canvasLogical;
        grp.framePx = framePx;
        grp.canvasPx = canvasPx;
        grp.windowPx = logicalToOutputPixelsUnclamped(baseFrameLogical, outLogical, effScale);
        grp.motion = motion;
        viewToGroupIdx.emplace(vid, groups.size());
        groups.push_back(std::move(grp));
    }

    // A pack or a morph can draw a decoration away from its window. The frame after the last one repaints the output.
    if (!outputPlan.isOffscreenCapture) {
        if (std::ranges::any_of(groups, [](const ViewDrawGroup& grp) {
                return grp.motion != ChainMotion::None;
            })) {
            m_outputsWithMovedChain.insert(outputPlan.output);
        } else if (m_outputsWithMovedChain.erase(outputPlan.output) > 0 && !outputPlan.hasFullDamage()) {
            outputPlan.renderDamagePx.clear();
            outputPlan.renderDamagePx.add(RectI{0, 0, outputPlan.pixelWidth, outputPlan.pixelHeight});
            return;
        }
    }

    if (groups.empty()) {
        for (const ViewId vid : tier0Views) {
            releaseChainCacheForViewOutput(vid, outputPlan.output, /*deferDestroy=*/true);
            m_lastViewLiftTier[vid] = ShaderLiftTier::ZeroCopy;
            ++m_tier0ViewCount;
        }
        return;
    }

    // Any decorated view disqualifies raw direct scanout and KMS overlay plane promotion,
    // including all-static chains whose output draws are OffscreenTexture/ExternalTexture.
    outputPlan.directScanoutEligible = false;
    outputPlan.directScanout.status = DirectScanoutStatus::Ineligible;
    outputPlan.overlayPlane.eligible = false;

    // Check whether any decorated view needs full-output damage expansion (outer padding outside
    // partial damage or floating live backdrop needing undamaged underlying windows).
    const bool fullDamageAlready = outputPlan.hasFullDamage();
    if (!fullDamageAlready) {
        bool needFullRebuild = false;
        for (const ViewDrawGroup& grp : groups) {
            const ViewHot* const vh = compositor.views().hot(grp.viewId);
            if (!vh) {
                continue;
            }
            if (grp.motion != ChainMotion::None || (vh->floating && grp.chain->anyNeedsBackdrop)) {
                needFullRebuild = true;
                break;
            }
            if (const Transform3DState* const tr3d = compositor.activeTransform3DForView(grp.viewId);
                tr3d && !tr3d->isIdentity()) {
                const RectI projLogical = tr3d->projectedBounds(vh->geometry, grp.canvasLogical);
                const RectI clampedProj = logicalToOutputPixels(projLogical, outLogical, outputPlan.pixelWidth,
                                                                outputPlan.pixelHeight, effScale,
                                                                /*expandForFractionalFilter=*/false);
                if (!clampedProj.isEmpty() && !outputPlan.renderDamagePx.coversRect(clampedProj)) {
                    needFullRebuild = true;
                    break;
                }
            }
            if (grp.chain->paddingLogical > 0 || grp.chain->builtinSsdBorderWidth > 0) {
                const RectI clampedCanvas =
                    grp.canvasPx.intersected(RectI{0, 0, outputPlan.pixelWidth, outputPlan.pixelHeight});
                if (!clampedCanvas.isEmpty() && !outputPlan.renderDamagePx.coversRect(clampedCanvas)) {
                    needFullRebuild = true;
                    break;
                }
            }
        }
        if (needFullRebuild) {
            outputPlan.renderDamagePx.clear();
            outputPlan.renderDamagePx.add(RectI{0, 0, outputPlan.pixelWidth, outputPlan.pixelHeight});
            return;
        }
    }

    for (const ViewId vid : tier0Views) {
        releaseChainCacheForViewOutput(vid, outputPlan.output, /*deferDestroy=*/true);
        m_lastViewLiftTier[vid] = ShaderLiftTier::ZeroCopy;
        ++m_tier0ViewCount;
    }

    // Build lookup for draw index -> group index so we can replace each view's draws in exact Z-order.
    std::pmr::vector<std::int32_t> drawToGroup(outputPlan.draws.size(), -1, frameMemory);
    for (std::size_t g = 0; g < groups.size(); ++g) {
        for (const std::size_t idx : groups[g].drawIndices) {
            drawToGroup[idx] = static_cast<std::int32_t>(g);
        }
    }

    const OutputHot* const outputHot = compositor.outputs().hot(outputPlan.output);
    const bool isHdr = outputHot && outputHot->hdrEnabled;
    // What a chain holds when it keeps the colors of an HDR window. An sRGB window needs no more than sRGB.
    const std::optional<ColorImageDescription> wideColors =
        TargetColors::ofPass(outputHot, PassColors::ExtendedSrgb).description();
    const auto isWideDraw = [&](const QuadDrawItem& item, std::span<const CustomShaderDrawData> customDraws) {
        const auto isWidePass = [&](std::uint32_t targetId) {
            return targetId != 0
                && std::ranges::any_of(framePlan.offscreenPasses, [targetId](const OffscreenPassPlan& pass) {
                       return pass.targetId == targetId && pass.colors != PassColors::Srgb;
                   });
        };
        if (!isCustomShaderDrawOp(item.op)) {
            return hasWideColors(item) || isWidePass(item.offscreenTargetId)
                || m_renderer->externalTextureHasWideColors(item.externalTextureId);
        }
        const SurfaceHot* const sh = item.surface.isValid() ? compositor.surfaces().hot(item.surface) : nullptr;
        if (sh && sh->committed.hasColorDescription && !sh->committed.colorDescription.isDefaultSrgb()) {
            return true;
        }
        if (item.customShaderIndex < 0 || static_cast<std::size_t>(item.customShaderIndex) >= customDraws.size()) {
            return false;
        }
        const CustomShaderDrawData& cd = customDraws[static_cast<std::size_t>(item.customShaderIndex)];
        return cd.usesHighlights || isWidePass(cd.sourceOffscreenTargetId) || isWidePass(cd.backdropOffscreenTargetId)
            || m_renderer->externalTextureHasWideColors(cd.sourceTextureId)
            || (cd.useStaticBackdrop && hasWideStaticBackdrop(compositor, outputPlan.output))
            || std::ranges::any_of(cd.userTextureOffscreenTargets, isWidePass)
            || std::ranges::any_of(std::views::iota(std::size_t{0}, cd.userTextureHandles.size()),
                                   [&](std::size_t slot) {
                                       return !cd.userTextureIsCached[slot]
                                           && m_renderer->externalTextureHasWideColors(cd.userTextureHandles[slot]);
                                   });
    };

    std::uint32_t nextTargetId = surfaceNextOffscreenTargetId(framePlan);
    const std::uint64_t nowNs = m_frameNs;
    const bool idlePaused = m_policy.pauseWhenIdle && m_policy.idleTimeoutMs > 0 && nowNs > m_lastActivityNs
        && (nowNs - m_lastActivityNs) >= (m_policy.idleTimeoutMs * 1'000'000ULL);
    const std::uint64_t liveStaticBackdropRev = compositor.staticBackdropRevision();
    const float outW = static_cast<float>(std::max<std::int32_t>(1, outputPlan.pixelWidth));
    const float outH = static_cast<float>(std::max<std::int32_t>(1, outputPlan.pixelHeight));

    const auto isUnderlayHaloStage = [](const ResolvedStage& st) -> bool {
        return (st.effect.id == QLatin1StringView("shadow") || st.effect.id == QLatin1StringView("glow"))
            && !st.effect.isMultipass && !st.effect.bufferFeedback && !st.effect.needsBackdrop;
    };

    const auto paramOf = [](const ResolvedStage& st, QLatin1StringView id) -> double {
        const auto* const declared = st.effect.findParameter(id);
        return declared ? st.friendlyParams.value(QString(id), declared->defaultValue).toDouble() : 0.0;
    };

    // The outer radii of the corners that a border pack cuts off, in output pixels. Without a band it cuts nothing.
    const auto cutCornerRadiiPx = [&](const ResolvedStage& st, double effScale) -> std::array<std::uint16_t, 4> {
        if (!st.effect.id.startsWith(QLatin1StringView("border"))) {
            return {0, 0, 0, 0};
        }
        // The border-double pack has two lines and a gap in place of one width.
        const double width =
            std::max(0.0,
                     paramOf(st, QLatin1StringView("borderWidth")) + paramOf(st, QLatin1StringView("outerWidth"))
                         + paramOf(st, QLatin1StringView("gapWidth")) + paramOf(st, QLatin1StringView("innerWidth")));
        const double radius = std::max(0.0, paramOf(st, QLatin1StringView("cornerRadius")));
        if (width <= 0.001 || radius <= 0.001) {
            return {0, 0, 0, 0};
        }
        const long topPx = st.styleBorder.widthSlot >= 0
            ? st.styleBorder.radiusPx(effScale) + st.styleBorder.widthPx(effScale)
            : std::lround((radius + width) * effScale);
        const auto top = static_cast<std::uint16_t>(std::clamp<long>(topPx, 0, 65535));
        const auto* const roundBottom = st.effect.findParameter(QStringLiteral("roundBottomCorners"));
        const bool roundsBottom = !roundBottom
            || st.friendlyParams.value(QStringLiteral("roundBottomCorners"), roundBottom->defaultValue).toBool();
        const std::uint16_t bottom = roundsBottom ? top : std::uint16_t{0};
        return {top, top, bottom, bottom};
    };

    std::pmr::vector<QuadDrawItem> rebuiltDraws(outputPlan.draws.get_allocator());
    rebuiltDraws.reserve(outputPlan.draws.size() + groups.size() * 2u);
    std::pmr::vector<bool> groupEmitted(groups.size(), false, frameMemory);
    // The draws in place of a window have the crop of the window.
    std::size_t firstOfGroup = 0;
    RectI cropOfGroup;
    const auto endGroup = [&] {
        for (std::size_t i = firstOfGroup; !cropOfGroup.isEmpty() && i < rebuiltDraws.size(); ++i) {
            rebuiltDraws[i].cropPixels = cropOfGroup;
        }
        cropOfGroup = RectI{};
    };

    for (std::size_t drawIdx = 0; drawIdx < outputPlan.draws.size(); ++drawIdx) {
        endGroup();
        const std::int32_t gIdx = drawToGroup[drawIdx];
        if (gIdx < 0) {
            rebuiltDraws.push_back(outputPlan.draws[drawIdx]);
            continue;
        }
        const std::size_t gi = static_cast<std::size_t>(gIdx);
        if (groupEmitted[gi]) {
            // Suppress remaining raw draws for this view (replaced by lifted or SurfaceChain output).
            continue;
        }
        groupEmitted[gi] = true;
        firstOfGroup = rebuiltDraws.size();
        const ViewDrawGroup& grp = groups[gi];
        // The old picture of a morph has a crop of its own.
        const auto isOldPicture = [&](std::size_t rawIdx) {
            return outputPlan.draws[rawIdx].crossfadePart == CrossfadePart::Old;
        };
        const auto croppedIdx = std::ranges::find_if_not(grp.drawIndices, isOldPicture);
        cropOfGroup = outputPlan.draws[croppedIdx != grp.drawIndices.end() ? *croppedIdx : drawIdx].cropPixels;
        const ViewHot* const vh = compositor.views().hot(grp.viewId);
        if (!vh) {
            continue;
        }

        const int stageCount = static_cast<int>(grp.chain->stages.size());

        // Tick per-view animation clock for animated stages.
        double timeSec = 0.0;
        float timeDeltaSec = 0.0f;
        std::int32_t frameNum = 0;
        if (grp.chain->anyAnimated) {
            const SurfaceHot* const sh = vh->surface.isValid() ? compositor.surfaces().hot(vh->surface) : nullptr;
            const bool surfaceVisible = (!sh || sh->committed.visible);
            const bool reducedMotionPaused = m_policy.reducedMotion || compositor.isReducedMotion();
            const bool unfocusedPaused = m_policy.animateFocusedOnly && compositor.activeView() != grp.viewId;
            const bool pauseView = reducedMotionPaused || idlePaused || unfocusedPaused
                || (m_policy.pauseWhenOccluded && (vh->minimized || vh->shaded || !surfaceVisible));
            tickViewClock(grp.viewId, nowNs, pauseView, timeSec, timeDeltaSec, frameNum);
        }

        // Compute effective view opacity including all ancestor scene nodes.
        float viewOpacity = 1.0f;
        for (NodeId cur = vh->viewRootNode; cur.isValid();) {
            const NodeHot* const nh = compositor.scene().hot(cur);
            if (!nh) {
                break;
            }
            viewOpacity *= std::clamp(nh->opacity, 0.0f, 1.0f);
            cur = nh->parent;
        }

        const Transform3DState* const tr3d = compositor.activeTransform3DForView(grp.viewId);
        const bool hasActive3D = (tr3d != nullptr && !tr3d->isIdentity());
        const bool isMoved = grp.motion != ChainMotion::None;
        const bool isForPack = grp.motion == ChainMotion::Pack;
        const bool isBuiltInMotion = grp.motion == ChainMotion::BuiltIn;
        const Transform2DState* const tr2d = isMoved ? compositor.activeTransform2DForView(grp.viewId) : nullptr;
        // The opacity of an animation fades the decoration too, so it is not in the picture of the window.
        const float motionOpacity = tr2d ? std::clamp(tr2d->curOpacity, 0.0f, 1.0f) : 1.0f;
        const auto present = [&](QuadDrawItem quad) {
            quad.dstPixels = grp.canvasPx;
            quad.srcUv = {0.0f, 0.0f, 1.0f, 1.0f};
            quad.opaque = false;
            quad.opacity =
                (hasActive3D ? std::clamp(tr3d->opacity, 0.0f, 1.0f) : 1.0f) * (isBuiltInMotion ? motionOpacity : 1.0f);
            if (hasActive3D) {
                quad.op = DrawOpKind::Quad3D;
                quad.hidesFarther = isWindowSolid(compositor, grp.viewId);
                quad.quad3DIndex = static_cast<std::int32_t>(outputPlan.quad3Ds.size());
                const RectI pivot = isBuiltInMotion ? viewPlacement(compositor, grp.viewId).pivot : vh->geometry;
                outputPlan.quad3Ds.push_back(Quad3DData::fromTransform3D(*tr3d, pivot, outLogical, effScale));
                outputPlan.needsDepthBuffer = true;
            }
            if (isForPack) {
                // The animation controller puts the pack in place of this draw.
                const SurfaceHot* const sh = compositor.surfaces().hot(vh->surface);
                quad.node = sh ? sh->contentNode : vh->viewRootNode;
                quad.surface = vh->surface;
                outputPlan.viewLayers.push_back(ViewLayer{
                    .view = grp.viewId,
                    .offscreenTargetId = quad.offscreenTargetId,
                    .externalTextureId = quad.externalTextureId,
                    .canvasLogical = {outLogical.x + grp.canvasPx.x / effScale,
                                      outLogical.y + grp.canvasPx.y / effScale, grp.canvasPx.width / effScale,
                                      grp.canvasPx.height / effScale},
                });
            }
            rebuiltDraws.push_back(quad);
        };

        // Lift a single non-distorting stage or tiled shared Dual-Kawase glass directly onto the main pass.
        if (!hasActive3D && !isMoved && stageCount == 1 && !grp.chain->fromBuiltinSsd && grp.chain->paddingLogical == 0
            && grp.drawIndices.size() == 1 && canLiftDirectSurface(compositor, grp.viewId)) {
            const QuadDrawItem& rawItem = outputPlan.draws[grp.drawIndices[0]];
            const bool identityUv = std::abs(rawItem.srcUv[0]) <= 1e-4f && std::abs(rawItem.srcUv[1]) <= 1e-4f
                && std::abs(rawItem.srcUv[2] - 1.0f) <= 1e-4f && std::abs(rawItem.srcUv[3] - 1.0f) <= 1e-4f;
            if (rawItem.op == DrawOpKind::TexturedSurface && rawItem.wobblyMeshIndex < 0
                && rawItem.dstPixels == grp.canvasPx && identityUv) {
                const ResolvedStage& stage = grp.chain->stages[0];
                const bool directNonDistort = (stage.effect.id == QLatin1StringView("border")
                                               || stage.effect.id == QLatin1StringView("border-rgb")
                                               || stage.effect.id == QLatin1StringView("opacity-tint"))
                    && !stage.effect.isMultipass && !stage.effect.bufferFeedback && !stage.effect.needsBackdrop;
                const bool directSharedGlass =
                    !vh->floating && stage.effect.needsBackdrop && stage.useSharedBlurredBackdrop;
                if (directNonDistort || directSharedGlass) {
                    const SurfaceHot* const sh = compositor.surfaces().hot(vh->surface);
                    CustomShaderDrawData cd;
                    populateStageCustomDraw(compositor, grp.viewId, stage, 0u, grp.canvasPx, grp.framePx, outputPlan,
                                            timeSec, timeDeltaSec, frameNum, cd);
                    cd.blendMode = CustomShaderBlendMode::PremultipliedAlpha;
                    cd.sourceOffscreenTargetId = 0;
                    cd.sourceTextureId = 0;
                    if (directSharedGlass) {
                        cd.programId = stage.sharedBackdropProgramId;
                        cd.programGeneration = stage.sharedBackdropProgramGeneration;
                        cd.bufferCount = 0;
                        cd.bufferScaleCount = 0;
                        cd.hasBackdrop = true;
                        cd.useStaticBackdrop = true;
                        cd.useSharedBlurredBackdrop = true;
                        cd.backdropOffscreenTargetId = 0;
                        cd.backdropRect = {
                            static_cast<float>(grp.canvasPx.x) / outW,
                            static_cast<float>(grp.canvasPx.y) / outH,
                            static_cast<float>(grp.canvasPx.width) / outW,
                            static_cast<float>(grp.canvasPx.height) / outH,
                        };
                        outputPlan.hasStaticBlur = true;
                        outputPlan.staticBlurCacheRevision = liveStaticBackdropRev;
                        const auto blurRadiusPx = static_cast<std::uint16_t>(
                            std::clamp<long>(std::lround(stage.requestedBlurRadiusLogical * effScale), 2l, 64l));
                        outputPlan.maxStaticBlurRadiusPx = std::max(outputPlan.maxStaticBlurRadiusPx, blurRadiusPx);
                        ++m_tier1SharedBackdropViewCount;
                    }

                    QuadDrawItem finalQuad;
                    finalQuad.op = DrawOpKind::SurfaceChainComposite;
                    finalQuad.node = sh->contentNode;
                    finalQuad.surface = vh->surface;
                    finalQuad.buffer = sh->committed.buffer;
                    finalQuad.dstPixels = grp.canvasPx;
                    finalQuad.opacity = std::clamp(rawItem.opacity, 0.0f, 1.0f);
                    finalQuad.opaque = false;
                    finalQuad.customShaderIndex = static_cast<std::int32_t>(outputPlan.customShaderDraws.size());
                    outputPlan.customShaderDraws.push_back(cd);
                    rebuiltDraws.push_back(finalQuad);

                    releaseChainCacheForViewOutput(grp.viewId, outputPlan.output, /*deferDestroy=*/true);
                    m_lastViewLiftTier[grp.viewId] = ShaderLiftTier::MainPass;
                    ++m_tier1MainPassViewCount;
                    ++m_augmentedChainCount;
                    continue;
                }
            }
        }

        // Lift built-in SSD borders and shadows, single-stage halos, opaque borders, or pure opacity onto the main
        // pass.
        bool canLiftMainPassLayers = false;
        bool emitNonSsdBorderOverlay = true;
        if (hasActive3D || isMoved) {
            canLiftMainPassLayers = false;
        } else if (grp.chain->fromBuiltinSsd) {
            canLiftMainPassLayers = (viewOpacity >= 0.999f);
            for (const ResolvedStage& st : grp.chain->stages) {
                // On the main pass the window stays below the band. The pack must cut it out below a translucent one.
                const bool showsWindow = grp.chain->builtinBorderCoversWindow
                    && st.effect.id == QLatin1StringView("border") && !isOpaqueBorderStage(st);
                if (showsWindow || (!isUnderlayHaloStage(st) && st.effect.id != QLatin1StringView("border"))) {
                    canLiftMainPassLayers = false;
                    break;
                }
            }
        } else if (stageCount == 1) {
            const ResolvedStage& st = grp.chain->stages[0];
            if (isUnderlayHaloStage(st)) {
                canLiftMainPassLayers = (viewOpacity >= 0.999f);
            } else if (isOpaqueBorderStage(st)) {
                const double bwLogical =
                    std::clamp(st.friendlyParams.value(QStringLiteral("borderWidth"), 2.0).toDouble(), 0.0, 20.0);
                const double crLogical =
                    std::clamp(st.friendlyParams.value(QStringLiteral("cornerRadius"), 8.0).toDouble(), 0.0, 64.0);
                if (bwLogical <= 0.001) {
                    canLiftMainPassLayers = true;
                    emitNonSsdBorderOverlay = false;
                } else if (viewOpacity >= 0.999f
                           && (crLogical <= 0.001
                               || (grp.drawIndices.size() == 1
                                   && outputPlan.draws[grp.drawIndices[0]].dstPixels == grp.framePx))) {
                    canLiftMainPassLayers = true;
                }
            } else if (st.effect.id == QLatin1StringView("opacity-tint") && !st.effect.isMultipass
                       && !st.effect.bufferFeedback) {
                const double tintStrength = st.friendlyParams.value(QStringLiteral("tintStrength"), 0.0).toDouble();
                const double extraOp =
                    std::clamp(st.friendlyParams.value(QStringLiteral("opacity"), 1.0).toDouble(), 0.0, 1.0);
                if (tintStrength <= 0.001 && (grp.drawIndices.size() == 1 || extraOp >= 0.999)) {
                    canLiftMainPassLayers = true;
                }
            }
        }

        if (canLiftMainPassLayers) {
            // 1. Emit underlay halo passes (shadow, glow) behind the view's native main-pass draws.
            for (int s = 0; s < stageCount; ++s) {
                const ResolvedStage& stage = grp.chain->stages[static_cast<std::size_t>(s)];
                if (!isUnderlayHaloStage(stage)) {
                    continue;
                }
                CustomShaderDrawData cd;
                populateStageCustomDraw(compositor, grp.viewId, stage, static_cast<std::size_t>(s), grp.canvasPx,
                                        grp.framePx, outputPlan, timeSec, timeDeltaSec, frameNum, cd);
                cd.blendMode = CustomShaderBlendMode::PremultipliedAlpha;
                cd.sourceOffscreenTargetId = 0;
                cd.sourceTextureId = 0;

                QuadDrawItem haloQuad;
                haloQuad.op = DrawOpKind::SurfaceChainComposite;
                haloQuad.dstPixels = grp.canvasPx;
                haloQuad.opacity = viewOpacity;
                haloQuad.opaque = false;
                haloQuad.customShaderIndex = static_cast<std::int32_t>(outputPlan.customShaderDraws.size());
                outputPlan.customShaderDraws.push_back(cd);
                rebuiltDraws.push_back(haloQuad);
            }

            // 2. Emit the view's native main-pass draws (with optional pure-opacity or border cornerRadii).
            float extraOpacity = 1.0f;
            bool applyMinOuterCornerRadii = false;
            std::array<std::uint16_t, 4> minOuterRadiiPx{0, 0, 0, 0};
            if (!grp.chain->fromBuiltinSsd && stageCount == 1) {
                const ResolvedStage& stage = grp.chain->stages[0];
                if (stage.effect.id == QLatin1StringView("opacity-tint")) {
                    extraOpacity = static_cast<float>(
                        std::clamp(stage.friendlyParams.value(QStringLiteral("opacity"), 1.0).toDouble(), 0.0, 1.0));
                } else if (stage.effect.id == QLatin1StringView("border") && emitNonSsdBorderOverlay) {
                    minOuterRadiiPx = cutCornerRadiiPx(stage, effScale);
                    applyMinOuterCornerRadii = minOuterRadiiPx[0] > 0;
                }
            }
            const std::int32_t belowBandPx = windowBelowBandPx(*grp.chain, effScale);
            for (const std::size_t rawIdx : grp.drawIndices) {
                QuadDrawItem rawCopy = outputPlan.draws[rawIdx];
                putCornersBelowBand(rawCopy, *grp.chain, grp.framePx, belowBandPx, effScale);
                if (extraOpacity < 0.999f) {
                    rawCopy.opacity *= extraOpacity;
                    rawCopy.opaque = false;
                }
                if (applyMinOuterCornerRadii) {
                    for (std::size_t c = 0; c < 4; ++c) {
                        if (rawCopy.cornerRadiiPx[c] < minOuterRadiiPx[c]) {
                            rawCopy.cornerRadiiPx[c] = minOuterRadiiPx[c];
                        }
                    }
                    rawCopy.opaque = false;
                }
                rebuiltDraws.push_back(rawCopy);
            }

            // 3. Emit main-pass border overlay pass on top of the frame.
            for (int s = 0; s < stageCount; ++s) {
                const ResolvedStage& stage = grp.chain->stages[static_cast<std::size_t>(s)];
                if (stage.effect.id != QLatin1StringView("border")) {
                    continue;
                }
                if (!grp.chain->fromBuiltinSsd && !emitNonSsdBorderOverlay) {
                    continue;
                }
                CustomShaderDrawData cd;
                populateStageCustomDraw(compositor, grp.viewId, stage, static_cast<std::size_t>(s), grp.framePx,
                                        grp.framePx, outputPlan, timeSec, timeDeltaSec, frameNum, cd);
                cd.blendMode = CustomShaderBlendMode::PremultipliedAlpha;
                cd.sourceOffscreenTargetId = 0;
                cd.sourceTextureId = 0;

                QuadDrawItem borderQuad;
                borderQuad.op = DrawOpKind::SurfaceChainComposite;
                borderQuad.dstPixels = grp.framePx;
                borderQuad.opacity = viewOpacity;
                borderQuad.opaque = false;
                borderQuad.customShaderIndex = static_cast<std::int32_t>(outputPlan.customShaderDraws.size());
                outputPlan.customShaderDraws.push_back(cd);
                rebuiltDraws.push_back(borderQuad);
            }

            releaseChainCacheForViewOutput(grp.viewId, outputPlan.output, /*deferDestroy=*/true);
            m_lastViewLiftTier[grp.viewId] = ShaderLiftTier::MainPass;
            ++m_tier1MainPassViewCount;
            ++m_augmentedChainCount;
            continue;
        }

        // Run multi-pack chains, floating live-backdrop glass, and custom packs through the Tier 2 offscreen chain.
        m_lastViewLiftTier[grp.viewId] = ShaderLiftTier::OffscreenChain;
        ++m_tier2OffscreenViewCount;

        // The blur behind the window reads what is below it on the output, so it is not in the chain. A pack with a
        // backdrop draws its own.
        if (!grp.chain->anyNeedsBackdrop && !hasActive3D) {
            // The packs of a chain also cut and fade the window, so the blur follows them.
            float chainOpacity = 1.0f;
            std::array<std::uint16_t, 4> cutRadiiPx{0, 0, 0, 0};
            for (const ResolvedStage& stage : grp.chain->stages) {
                if (stage.effect.id == QLatin1StringView("opacity-tint")) {
                    chainOpacity *=
                        static_cast<float>(std::clamp(paramOf(stage, QLatin1StringView("opacity")), 0.0, 1.0));
                }
                const std::array<std::uint16_t, 4> stageRadiiPx = cutCornerRadiiPx(stage, effScale);
                for (std::size_t c = 0; c < 4; ++c) {
                    cutRadiiPx[c] = std::max(cutRadiiPx[c], stageRadiiPx[c]);
                }
            }
            // The packs see the border of the style as a part of the frame, and the window starts inside it.
            const std::int32_t insetPx = bandOutsidePx(grp.chain->builtinSsdBorderWidth, effScale);
            for (std::uint16_t& radius : cutRadiiPx) {
                radius = static_cast<std::uint16_t>(std::max(0, static_cast<std::int32_t>(radius) - insetPx));
            }
            const RectI windowPx{grp.framePx.x + insetPx, grp.framePx.y + insetPx, grp.framePx.width - 2 * insetPx,
                                 grp.framePx.height - 2 * insetPx};
            for (const std::size_t rawIdx : grp.drawIndices) {
                if (outputPlan.draws[rawIdx].op != DrawOpKind::BlurBackdrop) {
                    continue;
                }
                QuadDrawItem blur = outputPlan.draws[rawIdx];
                blur.opacity *= chainOpacity;
                // The region of the client can be a part of the window, so the blur has the corners of the window as a
                // box.
                if (cutRadiiPx != std::array<std::uint16_t, 4>{0, 0, 0, 0}) {
                    for (std::size_t c = 0; c < 4; ++c) {
                        blur.cutoutCornerRadiiPx[c] = std::max(blur.cutoutCornerRadiiPx[c], cutRadiiPx[c]);
                    }
                    blur.cutoutPixels = windowPx;
                }
                rebuiltDraws.push_back(blur);
            }
        }

        // A window that moves without a pack has another picture in each frame.
        const int leadingStatic = isBuiltInMotion ? 0 : grp.chain->leadingStaticCount;
        ChainCacheKey cacheKey = buildChainCacheKey(compositor, grp.viewId, *grp.chain, grp.canvasPx, grp.framePx,
                                                    outLogical, effScale, liveStaticBackdropRev);
        const bool isWideView = isHdr
            && (hasWideContent(compositor, vh->viewRootNode)
                || (isBuiltInMotion && std::ranges::any_of(grp.drawIndices, [&](std::size_t rawIdx) {
                        return isWideDraw(outputPlan.draws[rawIdx], outputPlan.customShaderDraws);
                    })));
        // The targets are sRGB until a pack draws highlights or reads a picture that is wide.
        const auto widensChain = [&](const ResolvedStage& stage) {
            return isHdr
                && (stage.effect.usesHighlights
                    || (!vh->floating && stage.effect.needsBackdrop
                        && hasWideStaticBackdrop(compositor, outputPlan.output)));
        };
        if (isWideView
            || std::ranges::any_of(std::span(grp.chain->stages).first(static_cast<std::size_t>(leadingStatic)),
                                   widensChain)) {
            cacheKey.colors = wideColors;
        }

        const ChainCacheMapKey mapKey{grp.viewId, outputPlan.output};
        auto& cacheEntry = m_chainCaches[mapKey];
        const std::uint64_t completedCopySerial =
            (cacheEntry.externalId != 0) ? m_renderer->externalTextureCopySerial(cacheEntry.externalId) : 0;
        const bool cacheHit = (leadingStatic > 0) && cacheEntry.valid && cacheEntry.externalId != 0
            && cacheEntry.texture != nullptr && cacheEntry.key == cacheKey
            && completedCopySerial > cacheEntry.expectedCopySerialAfter;

        // Fast path 1: All-static composite cache hit -> single quad, zero shader stages.
        if (cacheHit && leadingStatic == stageCount) {
            QuadDrawItem cachedQuad;
            cachedQuad.op = DrawOpKind::ExternalTexture;
            cachedQuad.externalTextureId = cacheEntry.externalId;
            present(cachedQuad);
            ++m_staticCompositeCacheHits;
            ++m_augmentedChainCount;
            continue;
        }

        // Determine starting stage: either skip cached static prefix or capture the COMPLETE view subtree.
        int startStage = 0;
        std::uint32_t prevStageTargetId = 0;
        std::uint64_t prevStageExternalId = 0;
        PassColors chainColors = isWideView ? PassColors::ExtendedSrgb : PassColors::Srgb;

        if (cacheHit && leadingStatic > 0 && leadingStatic < stageCount) {
            startStage = leadingStatic;
            prevStageExternalId = cacheEntry.externalId;
            if (cacheKey.colors) {
                chainColors = PassColors::ExtendedSrgb;
            }
            ++m_staticPrefixCacheHits;
        } else {
            // Emit base capture OffscreenPassPlan from the complete view subtree (NOT damage-culled draws)
            // so partial damage never leaves undamaged titlebars or subsurfaces transparent in m_chainCaches.
            const std::uint32_t baseTargetId = nextTargetId++;
            framePlan.offscreenPasses.emplace_back(framePlan.offscreenPasses.get_allocator().resource());
            OffscreenPassPlan& basePass = framePlan.offscreenPasses.back();
            basePass.output = outputPlan.output;
            basePass.colors = chainColors;
            basePass.cacheNode = vh->viewRootNode;
            basePass.stageKind = PassStageKind::SurfaceDecoration;
            basePass.targetId = baseTargetId;
            basePass.pixelWidth = grp.canvasPx.width;
            basePass.pixelHeight = grp.canvasPx.height;
            basePass.scale = effScale;
            basePass.clearColor = {0.0f, 0.0f, 0.0f, 0.0f};
            if (isBuiltInMotion) {
                // The plan has the window where the animation shows it, with the old picture of a morph.
                for (const std::size_t rawIdx : grp.drawIndices) {
                    QuadDrawItem item = outputPlan.draws[rawIdx];
                    if (item.op == DrawOpKind::BlurBackdrop || motionOpacity <= 0.001f) {
                        continue;
                    }
                    if (item.op == DrawOpKind::Quad3D) {
                        // The chain is flat, and the picture of it is tilted.
                        item.op = item.externalTextureId != 0 ? DrawOpKind::ExternalTexture
                            : item.surface.isValid() && !isSinglePixelSurface(compositor, item.surface)
                            ? DrawOpKind::TexturedSurface
                            : DrawOpKind::SolidRect;
                        item.quad3DIndex = -1;
                        item.hidesFarther = false;
                        item.opacity /= std::max(0.001f, std::clamp(tr3d ? tr3d->opacity : 1.0f, 0.0f, 1.0f));
                    } else if (item.op == DrawOpKind::WobblySurface) {
                        item.op = DrawOpKind::TexturedSurface;
                    }
                    item.wobblyMeshIndex = -1;
                    item.opacity = std::min(1.0f, item.opacity / motionOpacity);
                    item.opaque = false;
                    if (isOldPicture(rawIdx)) {
                        // The old picture has the old decoration around it, and the chain draws the new one.
                        item.cropPixels =
                            item.cropPixels.isEmpty() ? grp.windowPx : item.cropPixels.intersected(grp.windowPx);
                        if (item.cropPixels.isEmpty()) {
                            continue;
                        }
                    } else {
                        item.cropPixels = RectI{};
                    }
                    item.dstPixels = item.dstPixels.translated(-grp.canvasPx.x, -grp.canvasPx.y);
                    if (!item.cutoutPixels.isEmpty()) {
                        item.cutoutPixels = item.cutoutPixels.translated(-grp.canvasPx.x, -grp.canvasPx.y);
                    }
                    if (!item.cropPixels.isEmpty()) {
                        item.cropPixels = item.cropPixels.translated(-grp.canvasPx.x, -grp.canvasPx.y);
                    }
                    basePass.draws.push_back(item);
                }
            } else {
                appendViewSubtreeCaptureDraws(compositor, *vh, vh->viewRootNode, 0, 0, 1.0f, outLogical, grp.canvasPx,
                                              effScale, basePass.draws,
                                              isForPack ? std::optional<float>(vh->opacity) : std::nullopt);
            }
            const std::int32_t belowBandPx = windowBelowBandPx(*grp.chain, effScale);
            for (QuadDrawItem& item : basePass.draws) {
                putCornersBelowBand(item, *grp.chain, grp.framePx.translated(-grp.canvasPx.x, -grp.canvasPx.y),
                                    belowBandPx, effScale);
            }
            prevStageTargetId = baseTargetId;
        }

        // Check whether any remaining stage needs a backdrop.
        bool remainingNeedsBackdrop = false;
        double maxSharedBlurRadiusLogical = 0.0;
        for (int s = startStage; s < stageCount; ++s) {
            const ResolvedStage& st = grp.chain->stages[static_cast<std::size_t>(s)];
            if (st.effect.needsBackdrop) {
                remainingNeedsBackdrop = true;
                if (st.useSharedBlurredBackdrop) {
                    maxSharedBlurRadiusLogical = std::max(maxSharedBlurRadiusLogical, st.requestedBlurRadiusLogical);
                }
            }
        }

        std::uint32_t liveBackdropTargetId = 0;
        bool isLiveBackdropWide = false;
        if (remainingNeedsBackdrop) {
            if (vh->floating) {
                // Floating window live backdrop: capture all draws stacked below this view over canvasPx.
                liveBackdropTargetId = nextTargetId++;
                framePlan.offscreenPasses.emplace_back(framePlan.offscreenPasses.get_allocator().resource());
                OffscreenPassPlan& bgPass = framePlan.offscreenPasses.back();
                bgPass.output = outputPlan.output;
                bgPass.stageKind = PassStageKind::SurfaceDecoration;
                bgPass.targetId = liveBackdropTargetId;
                bgPass.pixelWidth = grp.canvasPx.width;
                bgPass.pixelHeight = grp.canvasPx.height;
                bgPass.scale = effScale;
                bgPass.clearColor = {outputPlan.backgroundColor[0], outputPlan.backgroundColor[1],
                                     outputPlan.backgroundColor[2], 1.0f};

                for (const QuadDrawItem& belowItem : rebuiltDraws) {
                    // The mesh can move a draw into the canvas.
                    const RectI shown = belowItem.wobblyMeshIndex >= 0 && !isCustomShaderDrawOp(belowItem.op)
                        ? outputPlan.wobblyMeshes[static_cast<std::size_t>(belowItem.wobblyMeshIndex)]
                              .partOf(belowItem.dstPixels)
                              .bounds()
                        : belowItem.dstPixels;
                    const bool isBehind = shown.intersects(grp.canvasPx);
                    if (belowItem.op == DrawOpKind::Quad3D || !isBehind) {
                        continue;
                    }
                    isLiveBackdropWide |= isHdr && isWideDraw(belowItem, outputPlan.customShaderDraws);
                    QuadDrawItem copy = belowItem;
                    copy.dstPixels.x -= grp.canvasPx.x;
                    copy.dstPixels.y -= grp.canvasPx.y;
                    if (!copy.cutoutPixels.isEmpty()) {
                        copy.cutoutPixels.x -= grp.canvasPx.x;
                        copy.cutoutPixels.y -= grp.canvasPx.y;
                    }
                    if (!copy.cropPixels.isEmpty()) {
                        copy.cropPixels = copy.cropPixels.translated(-grp.canvasPx.x, -grp.canvasPx.y);
                    }
                    if (isCustomShaderDrawOp(copy.op) && copy.customShaderIndex >= 0
                        && static_cast<std::size_t>(copy.customShaderIndex) < outputPlan.customShaderDraws.size()) {
                        CustomShaderDrawData cdCopy =
                            outputPlan.customShaderDraws[static_cast<std::size_t>(copy.customShaderIndex)];
                        cdCopy.instanceKey = mixSurfaceHash64(cdCopy.instanceKey, 0xba5ec0de12345678ULL);
                        copy.customShaderIndex = static_cast<std::int32_t>(bgPass.customShaderDraws.size());
                        bgPass.customShaderDraws.push_back(cdCopy);
                    }
                    if (copy.wobblyMeshIndex >= 0) {
                        WobblyMeshPixels mesh = outputPlan.wobblyMeshes[static_cast<std::size_t>(copy.wobblyMeshIndex)];
                        mesh.translate(-grp.canvasPx.x, -grp.canvasPx.y);
                        copy.wobblyMeshIndex = static_cast<std::int32_t>(bgPass.wobblyMeshes.size());
                        bgPass.wobblyMeshes.push_back(mesh);
                    }
                    bgPass.draws.push_back(copy);
                }
                bgPass.colors = isLiveBackdropWide ? PassColors::ExtendedSrgb : PassColors::Srgb;
            } else {
                // Tiled window fast static backdrop: request Stage 3a static backdrop cache (BACKGROUND + BOTTOM).
                outputPlan.hasStaticBlur = true;
                outputPlan.staticBlurCacheRevision = liveStaticBackdropRev;
                if (maxSharedBlurRadiusLogical > 0.0) {
                    const auto blurRadiusPx = static_cast<std::uint16_t>(
                        std::clamp<long>(std::lround(maxSharedBlurRadiusLogical * effScale), 2l, 64l));
                    outputPlan.maxStaticBlurRadiusPx = std::max(outputPlan.maxStaticBlurRadiusPx, blurRadiusPx);
                }
            }
        }

        // Prepare GPU cache texture if this miss should populate the static prefix or all-static composite cache.
        std::uint64_t cacheCopyExtId = 0;
        const bool willCachePrefix = (leadingStatic > 0) && !cacheHit;
        if (willCachePrefix
            && ensureChainCacheTexture(cacheEntry, QSize(grp.canvasPx.width, grp.canvasPx.height), cacheKey.colors)) {
            cacheCopyExtId = cacheEntry.externalId;
        }

        // Emit stages [startStage .. stageCount - 1].
        for (int s = startStage; s < stageCount; ++s) {
            const ResolvedStage& stage = grp.chain->stages[static_cast<std::size_t>(s)];
            const bool isFinalStage = (s + 1 == stageCount);
            const bool isCacheCopyStage = willCachePrefix && (s + 1 == leadingStatic) && (cacheCopyExtId != 0);
            const bool renderIntoOffscreen = !isFinalStage || isCacheCopyStage || hasActive3D || isMoved;

            CustomShaderDrawData cd;
            populateStageCustomDraw(compositor, grp.viewId, stage, static_cast<std::size_t>(s), grp.canvasPx,
                                    grp.framePx, outputPlan, timeSec, timeDeltaSec, frameNum, cd);
            cd.blendMode =
                renderIntoOffscreen ? CustomShaderBlendMode::OpaqueReplace : CustomShaderBlendMode::PremultipliedAlpha;

            if (prevStageTargetId != 0) {
                cd.sourceOffscreenTargetId = prevStageTargetId;
                cd.sourceTextureId = 0;
            } else {
                cd.sourceOffscreenTargetId = 0;
                cd.sourceTextureId = prevStageExternalId;
            }

            if (widensChain(stage) || (vh->floating && stage.effect.needsBackdrop && isLiveBackdropWide)) {
                chainColors = PassColors::ExtendedSrgb;
            }
            if (stage.effect.needsBackdrop) {
                cd.hasBackdrop = true;
                if (vh->floating && liveBackdropTargetId != 0) {
                    cd.backdropOffscreenTargetId = liveBackdropTargetId;
                    cd.useStaticBackdrop = false;
                    cd.backdropRect = {0.0f, 0.0f, 1.0f, 1.0f};
                } else {
                    cd.backdropOffscreenTargetId = 0;
                    cd.useStaticBackdrop = true;
                    cd.backdropRect = {
                        static_cast<float>(grp.canvasPx.x) / outW,
                        static_cast<float>(grp.canvasPx.y) / outH,
                        static_cast<float>(grp.canvasPx.width) / outW,
                        static_cast<float>(grp.canvasPx.height) / outH,
                    };
                    if (stage.useSharedBlurredBackdrop) {
                        cd.programId = stage.sharedBackdropProgramId;
                        cd.programGeneration = stage.sharedBackdropProgramGeneration;
                        cd.bufferCount = 0;
                        cd.bufferScaleCount = 0;
                        cd.useSharedBlurredBackdrop = true;
                        ++m_tier1SharedBackdropViewCount;
                    }
                }
            }

            if (renderIntoOffscreen) {
                const std::uint32_t stageTargetId = nextTargetId++;
                framePlan.offscreenPasses.emplace_back(framePlan.offscreenPasses.get_allocator().resource());
                OffscreenPassPlan& stagePass = framePlan.offscreenPasses.back();
                stagePass.output = outputPlan.output;
                stagePass.colors = chainColors;
                stagePass.stageKind = PassStageKind::SurfaceDecoration;
                stagePass.targetId = stageTargetId;
                stagePass.pixelWidth = grp.canvasPx.width;
                stagePass.pixelHeight = grp.canvasPx.height;
                stagePass.scale = effScale;
                stagePass.clearColor = {0.0f, 0.0f, 0.0f, 0.0f};
                if (prevStageTargetId != 0) {
                    (void)stagePass.addDependency(prevStageTargetId);
                }
                if (cd.backdropOffscreenTargetId != 0) {
                    (void)stagePass.addDependency(cd.backdropOffscreenTargetId);
                }
                if (isCacheCopyStage) {
                    stagePass.copyToExternalTextureId = cacheCopyExtId;
                    cacheEntry.key = cacheKey;
                    cacheEntry.expectedCopySerialAfter = m_renderer->externalTextureCopySerial(cacheCopyExtId);
                    cacheEntry.valid = true;
                }

                QuadDrawItem stageQuad;
                stageQuad.op = DrawOpKind::SurfaceChainComposite;
                stageQuad.dstPixels = RectI{0, 0, grp.canvasPx.width, grp.canvasPx.height};
                stageQuad.opacity = 1.0f;
                stageQuad.opaque = false;
                stageQuad.customShaderIndex = static_cast<std::int32_t>(stagePass.customShaderDraws.size());
                stagePass.customShaderDraws.push_back(cd);
                stagePass.draws.push_back(stageQuad);

                prevStageTargetId = stageTargetId;
                prevStageExternalId = 0;

                if (isFinalStage) {
                    QuadDrawItem presentQuad;
                    presentQuad.op = DrawOpKind::OffscreenTexture;
                    presentQuad.offscreenTargetId = stageTargetId;
                    present(presentQuad);
                }
            } else {
                QuadDrawItem finalQuad;
                finalQuad.op = DrawOpKind::SurfaceChainComposite;
                finalQuad.dstPixels = grp.canvasPx;
                finalQuad.opacity = 1.0f;
                finalQuad.opaque = false;
                finalQuad.customShaderIndex = static_cast<std::int32_t>(outputPlan.customShaderDraws.size());
                outputPlan.customShaderDraws.push_back(cd);
                rebuiltDraws.push_back(finalQuad);
            }
        }

        ++m_augmentedChainCount;
    }

    endGroup();
    outputPlan.draws = std::move(rebuiltDraws);
}

std::unique_ptr<QRhiTexture>
SurfaceDecorationController::renderDecoratedView(Compositor& compositor, ViewId viewId, const ResolvedChain& chain,
                                                 const OutputFramePlan& outputPlan, const RectI& outputLogical,
                                                 const RectI& canvasPx, const RectI& framePx, OutputId wideColors)
{
    QRhi* const rhi = m_renderer->device()->rhi();
    const ViewHot* const vh = compositor.views().hot(viewId);
    const double scale = outputPlan.scale;
    const std::int32_t pxW = std::max<std::int32_t>(1, canvasPx.width);
    const std::int32_t pxH = std::max<std::int32_t>(1, canvasPx.height);
    const RectI localCanvasPx{0, 0, pxW, pxH};
    const PassColors colors = wideColors.isValid() ? PassColors::ExtendedSrgb : PassColors::Srgb;

    auto texture =
        std::unique_ptr<QRhiTexture>(rhi->newTexture(wideColors.isValid() ? QRhiTexture::RGBA16F : QRhiTexture::RGBA8,
                                                     QSize(pxW, pxH), 1, QRhiTexture::UsedAsTransferSource));
    if (!texture || !texture->create()) {
        return nullptr;
    }
    const std::uint64_t tempExtId = m_renderer->registerExternalTexture(texture.get(), rhi->isYUpInFramebuffer());
    if (tempExtId == 0) {
        return nullptr;
    }

    FramePlan capPlan(std::pmr::get_default_resource());
    std::uint32_t nextTargetId = 2000u;

    // 1. Base surface + SSD titlebar chrome pass.
    const std::uint32_t baseTargetId = nextTargetId++;
    capPlan.offscreenPasses.emplace_back(capPlan.offscreenPasses.get_allocator().resource());
    OffscreenPassPlan& basePass = capPlan.offscreenPasses.back();
    basePass.output = outputPlan.output;
    basePass.colors = colors;
    basePass.colorOutput = wideColors;
    basePass.targetId = baseTargetId;
    basePass.pixelWidth = pxW;
    basePass.pixelHeight = pxH;
    basePass.scale = scale;
    basePass.clearColor = {0.0f, 0.0f, 0.0f, 0.0f};
    appendViewSubtreeCaptureDraws(compositor, *vh, vh->viewRootNode, 0, 0, 1.0f, outputLogical, canvasPx, scale,
                                  basePass.draws);
    const std::int32_t belowBandPx = windowBelowBandPx(chain, scale);
    for (QuadDrawItem& item : basePass.draws) {
        putCornersBelowBand(item, chain, framePx.translated(-canvasPx.x, -canvasPx.y), belowBandPx, scale);
    }

    const double timeSec = viewTimeSeconds(viewId);
    std::uint32_t prevTargetId = baseTargetId;
    const std::size_t stageCount = chain.stages.size();
    for (std::size_t s = 0; s < stageCount; ++s) {
        const ResolvedStage& stage = chain.stages[s];
        const std::uint32_t stageTargetId = nextTargetId++;
        capPlan.offscreenPasses.emplace_back(capPlan.offscreenPasses.get_allocator().resource());
        OffscreenPassPlan& stagePass = capPlan.offscreenPasses.back();
        stagePass.output = outputPlan.output;
        stagePass.colors = colors;
        stagePass.colorOutput = wideColors;
        stagePass.targetId = stageTargetId;
        stagePass.pixelWidth = pxW;
        stagePass.pixelHeight = pxH;
        stagePass.scale = scale;
        stagePass.clearColor = {0.0f, 0.0f, 0.0f, 0.0f};
        if (s + 1 == stageCount) {
            stagePass.copyToExternalTextureId = tempExtId;
        }

        CustomShaderDrawData cd;
        populateStageCustomDraw(compositor, viewId, stage, s, canvasPx, framePx, outputPlan, timeSec, 0.0f, 0, cd);
        cd.blendMode = CustomShaderBlendMode::OpaqueReplace;
        cd.sourceOffscreenTargetId = prevTargetId;
        if (stage.effect.needsBackdrop && outputPlan.output.isValid()
            && m_renderer->hasStaticBackdropTexture(outputPlan.output)) {
            const float outW = static_cast<float>(std::max<std::int32_t>(1, outputPlan.pixelWidth));
            const float outH = static_cast<float>(std::max<std::int32_t>(1, outputPlan.pixelHeight));
            cd.hasBackdrop = true;
            cd.useStaticBackdrop = true;
            cd.backdropRect = {
                static_cast<float>(canvasPx.x) / outW,
                static_cast<float>(canvasPx.y) / outH,
                static_cast<float>(canvasPx.width) / outW,
                static_cast<float>(canvasPx.height) / outH,
            };
        }

        QuadDrawItem q;
        q.op = DrawOpKind::SurfaceChainComposite;
        q.dstPixels = localCanvasPx;
        q.opacity = 1.0f;
        q.opaque = false;
        q.customShaderIndex = static_cast<std::int32_t>(stagePass.customShaderDraws.size());
        stagePass.customShaderDraws.push_back(cd);
        stagePass.draws.push_back(q);
        prevTargetId = stageTargetId;
    }

    m_inCapture = true;
    const bool isDrawn = m_renderer->executeFramePlan(compositor, capPlan, compositor.currentMonotonicNs())
        && m_renderer->externalTextureCopySerial(tempExtId) > 0;
    m_inCapture = false;
    m_renderer->unregisterExternalTexture(tempExtId);
    return isDrawn ? std::move(texture) : nullptr;
}

bool SurfaceDecorationController::captureDecoratedComposite(Compositor& compositor, ViewId viewId,
                                                            SnapshotCaptureFlags flags,
                                                            SnapshotCaptureResult& outResult)
{
    if (m_inCapture || !m_renderer || !m_renderer->isInitialized() || !m_renderer->device()
        || !m_renderer->device()->rhi()) {
        return false;
    }
    QRhi* const rhi = m_renderer->device()->rhi();
    if (rhi->isRecordingFrame()) {
        return false;
    }
    const ViewHot* const vh = compositor.views().hot(viewId);
    if (!vh || !vh->viewRootNode.isValid() || vh->geometry.isEmpty()) {
        return false;
    }

    // A capture can run between two ticks. Ask for the tiled state of this view again.
    m_tickTiled.erase(viewId);
    const ResolvedChain* const chainPtr = cachedViewChain(compositor, viewId);
    if (!chainPtr || chainPtr->stages.empty()) {
        return false;
    }
    const ResolvedChain& chain = *chainPtr;

    double scale = 1.0;
    OutputId outputId = vh->output;
    if (outputId.isValid()) {
        if (const OutputHot* const oh = compositor.outputs().hot(outputId);
            oh && std::isfinite(oh->fractionalScale) && oh->fractionalScale > 0.01) {
            scale = oh->fractionalScale;
        }
    } else {
        for (const OutputId oid : compositor.outputs().ids()) {
            if (const OutputHot* const oh = compositor.outputs().hot(oid);
                oh && oh->enabled && oh->logicalGeometry.intersects(vh->geometry)) {
                outputId = oid;
                if (std::isfinite(oh->fractionalScale) && oh->fractionalScale > 0.01) {
                    scale = oh->fractionalScale;
                }
                break;
            }
        }
    }

    const RectI baseFrameLogical = viewFrameLogical(compositor, viewId);
    const RectI frameLogical = expandBuiltInSsdFrame(baseFrameLogical, chain);
    if (frameLogical.isEmpty()) {
        return false;
    }
    const std::int32_t pad = chain.paddingLogical;
    const RectI canvasLogical{frameLogical.x - pad, frameLogical.y - pad, frameLogical.width + 2 * pad,
                              frameLogical.height + 2 * pad};

    OutputFramePlan syntheticOutPlan(std::pmr::get_default_resource());
    syntheticOutPlan.output = outputId;
    syntheticOutPlan.scale = scale;
    if (const OutputHot* const oh = outputId.isValid() ? compositor.outputs().hot(outputId) : nullptr) {
        syntheticOutPlan.pixelWidth = oh->pixelWidth;
        syntheticOutPlan.pixelHeight = oh->pixelHeight;
    } else {
        syntheticOutPlan.pixelWidth =
            std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(canvasLogical.width * scale)));
        syntheticOutPlan.pixelHeight =
            std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(canvasLogical.height * scale)));
    }
    const RectI outLogical = surfaceOutputLogicalBounds(compositor, outputId, syntheticOutPlan);
    const auto [outFramePx, outCanvasPx] = chainPixels(chain, baseFrameLogical, canvasLogical, outLogical, scale);
    const std::int32_t pxW = std::max<std::int32_t>(1, outCanvasPx.width);
    const std::int32_t pxH = std::max<std::int32_t>(1, outCanvasPx.height);
    const bool immediate = hasSnapshotCaptureFlag(flags, SnapshotCaptureFlags::Immediate);
    const bool yInv = rhi->isYUpInFramebuffer();

    // The sRGB picture is for screen captures and for SDR outputs. An animation on an HDR output needs the other
    // colors.
    std::vector<OutputId> wideOutputs;
    const bool isForReadback = hasSnapshotCaptureFlag(flags, SnapshotCaptureFlags::Upright);
    if (!isForReadback
        && (hasWideContent(compositor, vh->viewRootNode)
            || std::ranges::any_of(chain.stages,
                                   [](const ResolvedStage& stage) {
                                       return stage.effect.usesHighlights;
                                   })
            || (chain.anyNeedsBackdrop && outputId.isValid() && hasWideStaticBackdrop(compositor, outputId)))) {
        std::vector<ColorImageDescription> added;
        for (const OutputId id : compositor.outputs().ids()) {
            const OutputHot* const oh = compositor.outputs().hot(id);
            if (!oh || !oh->enabled || !oh->hdrEnabled) {
                continue;
            }
            const ColorImageDescription colors = *TargetColors::ofPass(oh, PassColors::ExtendedSrgb).description();
            if (std::ranges::none_of(added, [&](const ColorImageDescription& other) {
                    return haveSameColors(other, colors);
                })) {
                added.push_back(colors);
                wideOutputs.push_back(id);
            }
        }
    }

    // Fast path: copy the live all-static cached composite directly if its full ChainCacheKey matches and
    // its GPU copy has already completed.
    if (wideOutputs.empty() && outputId.isValid()
        && chain.leadingStaticCount == static_cast<int>(chain.stages.size())) {
        const ChainCacheKey expectedKey = buildChainCacheKey(compositor, viewId, chain, outCanvasPx, outFramePx,
                                                             outLogical, scale, compositor.staticBackdropRevision());
        const ChainCacheMapKey mapKey{viewId, outputId};
        if (const auto cit = m_chainCaches.find(mapKey); cit != m_chainCaches.end() && cit->second.valid
            && cit->second.externalId != 0 && cit->second.texture && cit->second.key == expectedKey
            && m_renderer->externalTextureCopySerial(cit->second.externalId) > cit->second.expectedCopySerialAfter
            && cit->second.texture->pixelSize() == QSize(pxW, pxH)) {
            auto snapTex = std::unique_ptr<QRhiTexture>(
                rhi->newTexture(QRhiTexture::RGBA8, QSize(pxW, pxH), 1, QRhiTexture::UsedAsTransferSource));
            if (snapTex && snapTex->create()) {
                QRhiCommandBuffer* cb = nullptr;
                const QRhi::FrameOpResult beginRes = rhi->beginOffscreenFrame(&cb);
                if (beginRes == QRhi::FrameOpSuccess && cb) {
                    QRhiResourceUpdateBatch* const batch = rhi->nextResourceUpdateBatch();
                    if (batch) {
                        batch->copyTexture(snapTex.get(), cit->second.texture.get());
                        cb->resourceUpdate(batch);
                        const QRhi::FrameOpResult endRes = rhi->endOffscreenFrame();
                        if (endRes == QRhi::FrameOpSuccess) {
                            if (immediate) {
                                rhi->finish();
                            }
                            const std::uint64_t extId = m_renderer->adoptOwnedSnapshotTexture(std::move(snapTex), yInv);
                            if (extId != 0) {
                                outResult.textureId = extId;
                                outResult.canvasRect = canvasLogical;
                                outResult.frameRect = frameLogical;
                                outResult.bufferTransform = 0;
                                outResult.formatFlags = QuadFormatFlags::None;
                                outResult.isComposite = true;
                                return true;
                            }
                        } else if (endRes == QRhi::FrameOpDeviceLost) {
                            m_renderer->markDeviceLost();
                        }
                    } else {
                        (void)rhi->endOffscreenFrame();
                    }
                } else if (beginRes == QRhi::FrameOpDeviceLost) {
                    m_renderer->markDeviceLost();
                }
            }
        }
    }

    // Offscreen capture path: execute the full decoration chain into fresh owned snapshot textures.
    std::unique_ptr<QRhiTexture> picture =
        renderDecoratedView(compositor, viewId, chain, syntheticOutPlan, outLogical, outCanvasPx, outFramePx, {});
    if (!picture) {
        return false;
    }
    std::vector<std::pair<OutputId, std::unique_ptr<QRhiTexture>>> widePictures;
    for (const OutputId id : wideOutputs) {
        widePictures.emplace_back(
            id,
            renderDecoratedView(compositor, viewId, chain, syntheticOutPlan, outLogical, outCanvasPx, outFramePx, id));
    }
    if (immediate) {
        rhi->finish();
    }
    const std::uint64_t ownedExtId = m_renderer->adoptOwnedSnapshotTexture(std::move(picture), yInv);
    if (ownedExtId == 0) {
        return false;
    }
    for (auto& [id, texture] : widePictures) {
        const OutputHot* const oh = compositor.outputs().hot(id);
        m_renderer->addWidePicture(ownedExtId, std::move(texture), yInv,
                                   *TargetColors::ofPass(oh, PassColors::ExtendedSrgb).description());
    }
    outResult.textureId = ownedExtId;
    outResult.canvasRect = canvasLogical;
    outResult.frameRect = frameLogical;
    outResult.bufferTransform = 0;
    outResult.formatFlags = QuadFormatFlags::None;
    outResult.isComposite = true;
    return true;
}

void SurfaceDecorationController::onBeforeDeviceReset()
{
    releaseAllChainCaches(/*deferDestroy=*/false);
    m_chromeCache.releaseGpuResources(m_compositor, m_renderer, /*deferDestroy=*/false);
    m_packProgramIds.clear();
    m_sharedBackdropProgramIds.clear();
    m_resolvedChains.clear();
    m_tickTiled.clear();
    m_cachedTextureHandles.clear();
}

void SurfaceDecorationController::onAfterDeviceReset(bool recovered)
{
    if (recovered && m_compositor) {
        m_compositor->damageAllOutputs();
    }
}

void SurfaceDecorationController::handlePreFrame(void* userData, std::uint32_t timestampMs)
{
    if (auto* self = static_cast<SurfaceDecorationController*>(userData)) {
        self->preFrameSync(timestampMs);
    }
}

void SurfaceDecorationController::handleSurfaceAugment(void* userData, const Compositor& compositor,
                                                       FramePlan& framePlan, OutputFramePlan& outputPlan)
{
    if (auto* self = static_cast<SurfaceDecorationController*>(userData)) {
        self->augmentFramePlan(compositor, framePlan, outputPlan);
    }
}

bool SurfaceDecorationController::handleSurfaceCapture(void* userData, Compositor& compositor, ViewId viewId,
                                                       SnapshotCaptureFlags flags, SnapshotCaptureResult* outResult)
{
    auto* self = static_cast<SurfaceDecorationController*>(userData);
    if (!self || !outResult) {
        return false;
    }
    return self->captureDecoratedComposite(compositor, viewId, flags, *outResult);
}

void SurfaceDecorationController::handleBeforeDeviceReset(void* userData)
{
    if (auto* self = static_cast<SurfaceDecorationController*>(userData)) {
        self->onBeforeDeviceReset();
    }
}

void SurfaceDecorationController::handleAfterDeviceReset(void* userData, bool recovered)
{
    if (auto* self = static_cast<SurfaceDecorationController*>(userData)) {
        self->onAfterDeviceReset(recovered);
    }
}

} // namespace Phosphor
