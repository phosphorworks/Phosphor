// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <gpu/AnimationPackController.h>

#include <core/Compositor.h>
#include <core/Trace.h>
#include <gpu/MotionRuntime.h>
#include <gpu/Renderer.h>
#include <gpu/ShaderParamDecode.h>

#include <PhosphorAnimation/ProfilePaths.h>
#include <PhosphorShaders/ShaderPreset.h>
#include <PhosphorShaders/ShaderPresetRegistry.h>

#include <QColor>
#include <QDir>
#include <QFileInfo>
#include <QObject>

#include <algorithm>
#include <cmath>
#include <vector>

namespace Phosphor {

namespace {

[[nodiscard]] QString passthroughVertexSource()
{
    return QStringLiteral(
        "#version 450\n"
        "#include <animation_uniforms.glsl>\n"
        "layout(location = 0) in vec2 position;\n"
        "layout(location = 1) in vec2 texCoord;\n"
        "layout(location = 0) out vec2 vTexCoord;\n"
        "void main() {\n"
        "    vTexCoord = texCoord;\n"
        "    gl_Position = qt_Matrix * vec4(position, 0.0, 1.0);\n"
        "}\n");
}

[[nodiscard]] QString defaultAnchorVertexSource()
{
    return QStringLiteral(
        "#version 450\n"
        "#include <animation_uniforms.glsl>\n"
        "layout(location = 0) in vec2 position;\n"
        "layout(location = 1) in vec2 texCoord;\n"
        "layout(location = 0) out vec2 vTexCoord;\n"
        "void main() {\n"
        "    vec2 rectSize = max(iAnchorRectInTexture.zw, vec2(1.0e-5));\n"
        "    vTexCoord = (texCoord - iAnchorRectInTexture.xy) / rectSize;\n"
        "    gl_Position = qt_Matrix * vec4(position, 0.0, 1.0);\n"
        "}\n");
}

[[nodiscard]] bool usesPassthroughVertex(const PhosphorAnimationShaders::AnimationShaderEffect& effect)
{
    if (effect.fboExtentKind == PhosphorAnimationShaders::AnimationShaderEffect::FboExtentKind::Surface) {
        return true;
    }
    return effect.appliesTo.contains(QLatin1StringView("desktop"))
        || effect.appliesTo.contains(QLatin1StringView("strip"));
}

[[nodiscard]] QString appearanceEventPath(TransformAnimationKind kind)
{
    switch (kind) {
    case TransformAnimationKind::Open:
        return PhosphorAnimation::ProfilePaths::WindowOpen;
    case TransformAnimationKind::Close:
        return PhosphorAnimation::ProfilePaths::WindowClose;
    case TransformAnimationKind::Minimize:
    case TransformAnimationKind::Unminimize:
        return PhosphorAnimation::ProfilePaths::WindowMinimize;
    case TransformAnimationKind::Focus:
        return PhosphorAnimation::ProfilePaths::WindowFocus;
    }
    return PhosphorAnimation::ProfilePaths::WindowOpen;
}

[[nodiscard]] QString geometryEventPath(LayoutCrossfadeKind kind)
{
    switch (kind) {
    case LayoutCrossfadeKind::PlaceIn:
        return PhosphorAnimation::ProfilePaths::WindowPlaceIn;
    case LayoutCrossfadeKind::PlaceOut:
        return PhosphorAnimation::ProfilePaths::WindowPlaceOut;
    case LayoutCrossfadeKind::LayoutSwitch:
    default:
        return PhosphorAnimation::ProfilePaths::WindowLayoutSwitch;
    }
}

[[nodiscard]] std::uint16_t clampPackGridSubdivisions(int subdivisions) noexcept
{
    if (subdivisions <= 1) {
        return 1;
    }
    return static_cast<std::uint16_t>(
        std::clamp<int>(subdivisions, 1, static_cast<int>(CustomShaderDrawData::kMaxGridSubdivisions)));
}

[[nodiscard]] RectI outputLogicalBounds(const Compositor& compositor, OutputId outputId,
                                        const OutputFramePlan& plan) noexcept
{
    if (const OutputHot* const oh = compositor.outputs().hot(outputId); oh && !oh->logicalGeometry.isEmpty()) {
        return oh->logicalGeometry;
    }
    const double effScale = (std::isfinite(plan.scale) && plan.scale > 0.01) ? plan.scale : 1.0;
    return RectI{0, 0, std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(plan.pixelWidth / effScale))),
                 std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(plan.pixelHeight / effScale)))};
}

} // namespace

AnimationPackController::AnimationPackController()
{
    m_effectsChangedConn =
        QObject::connect(&m_registry, &PhosphorAnimationShaders::AnimationShaderRegistry::effectsChanged, [this]() {
            onRegistryEffectsChanged();
        });
}

AnimationPackController::~AnimationPackController()
{
    QObject::disconnect(m_effectsChangedConn);
    detach();
}

void AnimationPackController::seedAnimationPresets()
{
    if (!m_motion) {
        return;
    }
    PhosphorShaders::seedPackPresets(m_motion->presetStore().registry(), PhosphorShaders::ShaderFamily::Animation,
                                     m_registry.availableEffects());
}

void AnimationPackController::pruneClosingRuleOverrides(const Compositor& compositor)
{
    if (m_closingRuleOverrides.empty()) {
        return;
    }
    for (auto it = m_closingRuleOverrides.begin(); it != m_closingRuleOverrides.end();) {
        bool referenced = false;
        for (const GhostId gid : compositor.ghosts().ids()) {
            if (const GhostHot* const gh = compositor.ghosts().hot(gid); gh && gh->sourceView == it->first) {
                referenced = true;
                break;
            }
        }
        if (!referenced) {
            it = m_closingRuleOverrides.erase(it);
        } else {
            ++it;
        }
    }
}

void AnimationPackController::onRegistryEffectsChanged()
{
    m_packProgramIds.clear();
    m_cachedTextureHandles.clear();
    m_paramCache.clear();
    m_paramCacheNext = 0;
    seedAnimationPresets();
    syncCompositorFlags();
    if (m_renderer && m_registry.hasEffect(defaultOpenClosePackId())) {
        (void)requestBakePack(defaultOpenClosePackId());
    }
}

void AnimationPackController::attach(Compositor& compositor, Renderer& renderer, MotionRuntime& motion)
{
    detach();
    m_compositor = &compositor;
    m_renderer = &renderer;
    m_motion = &motion;
    m_passStageId =
        m_renderer->addPassStage(PassStageKind::Animation, &AnimationPackController::handleFramePlanStage, this);
    seedAnimationPresets();
    syncCompositorFlags();
    if (m_registry.hasEffect(defaultOpenClosePackId())) {
        (void)requestBakePack(defaultOpenClosePackId());
    }
}

void AnimationPackController::detach()
{
    if (m_renderer && m_passStageId != 0) {
        (void)m_renderer->removePassStage(m_passStageId);
    }
    m_passStageId = 0;
    if (m_compositor) {
        m_compositor->setFocusAnimationEnabled(false);
        m_compositor->setHeldMoveAnimationEnabled(false);
    }
    m_compositor = nullptr;
    m_renderer = nullptr;
    m_motion = nullptr;
    m_packProgramIds.clear();
    m_cachedTextureHandles.clear();
    m_paramCache.clear();
    m_paramCacheNext = 0;
    m_outputsWithSurfaceExtentDraw.clear();
    m_viewRuleOverrides.clear();
    m_closingRuleOverrides.clear();
}

ShaderLiftTier AnimationPackController::classifyAnimationLiftTier(
    const PhosphorAnimationShaders::AnimationShaderEffect& effect) noexcept
{
    if (!effect.isValid()) {
        return ShaderLiftTier::ZeroCopy;
    }
    if (effect.isMultipass || effect.bufferFeedback || !effect.bufferShaderPaths.isEmpty()
        || effect.geometryGridSubdivisions > 1
        || effect.fboExtentKind == PhosphorAnimationShaders::AnimationShaderEffect::FboExtentKind::Surface) {
        return ShaderLiftTier::OffscreenChain;
    }
    static constexpr std::array<QLatin1StringView, 5> kSimpleAnchorPacks = {
        QLatin1StringView("fade"),      QLatin1StringView("fadecolor"), QLatin1StringView("slide"),
        QLatin1StringView("slidefade"), QLatin1StringView("popin"),
    };
    for (const QLatin1StringView simpleId : kSimpleAnchorPacks) {
        if (effect.id == simpleId) {
            return ShaderLiftTier::MainPass;
        }
    }
    return ShaderLiftTier::OffscreenChain;
}

void AnimationPackController::setViewRuleOverrides(ViewId viewId, ViewRuleOverrides overrides)
{
    if (!viewId.isValid()) {
        return;
    }
    if (!overrides.excluded && overrides.eventOverrides.isEmpty()) {
        if (m_viewRuleOverrides.erase(viewId) > 0) {
            syncCompositorFlags();
        }
        return;
    }
    if (const auto it = m_viewRuleOverrides.find(viewId); it != m_viewRuleOverrides.end() && it->second == overrides) {
        return;
    }
    m_viewRuleOverrides[viewId] = std::move(overrides);
    syncCompositorFlags();
}

void AnimationPackController::clearViewRuleOverrides(ViewId viewId)
{
    const auto it = m_viewRuleOverrides.find(viewId);
    if (it == m_viewRuleOverrides.end()) {
        return;
    }
    if (m_compositor) {
        for (const GhostId gid : m_compositor->ghosts().ids()) {
            if (const GhostHot* const gh = m_compositor->ghosts().hot(gid); gh && gh->sourceView == viewId) {
                m_closingRuleOverrides[viewId] = it->second;
                break;
            }
        }
    }
    m_viewRuleOverrides.erase(it);
    syncCompositorFlags();
}

void AnimationPackController::addPackSearchPath(const QString& path, PhosphorFsLoader::LiveReload liveReload)
{
    m_registry.addSearchPath(path, liveReload);
    seedAnimationPresets();
}

void AnimationPackController::addPackSearchPaths(const QStringList& paths, PhosphorFsLoader::LiveReload liveReload)
{
    m_registry.addSearchPaths(paths, liveReload);
    seedAnimationPresets();
}

QStringList AnimationPackController::availablePackIds() const
{
    return m_registry.effectIds();
}

bool AnimationPackController::effectAppliesToClass(const PhosphorAnimationShaders::AnimationShaderEffect& effect,
                                                   QLatin1StringView eventClass)
{
    if (effect.appliesTo.isEmpty()) {
        // Universal packs apply to single-surface appearance and geometry classes only.
        return eventClass == QLatin1StringView("appearance") || eventClass == QLatin1StringView("geometry");
    }
    return effect.appliesTo.contains(eventClass);
}

ShaderParamBlock AnimationPackController::translateParams(const PhosphorAnimationShaders::AnimationShaderEffect& effect,
                                                          const QVariantMap& friendlyParams)
{
    return decodeShaderParamBlock(
        PhosphorAnimationShaders::AnimationShaderRegistry::translateAnimationParams(effect, friendlyParams));
}

ShaderParamBlock AnimationPackController::cachedParams(const PhosphorAnimationShaders::AnimationShaderEffect& effect,
                                                       const QVariantMap& friendlyParams, std::uint64_t generation)
{
    // The frame path resolves the pack of each animated draw in each frame. The parameters of a
    // running animation do not change, so the translation of one frame serves the next.
    for (const ParamCacheEntry& entry : m_paramCache) {
        if (entry.generation == generation && entry.effectId == effect.id && entry.friendlyParams == friendlyParams) {
            return entry.block;
        }
    }
    ++m_paramTranslationCount;
    ParamCacheEntry entry{effect.id, friendlyParams, generation, translateParams(effect, friendlyParams)};
    const ShaderParamBlock block = entry.block;
    if (m_paramCache.size() < kParamCacheCapacity) {
        m_paramCache.push_back(std::move(entry));
    } else {
        // Full: replace the oldest entry.
        m_paramCache[m_paramCacheNext] = std::move(entry);
        m_paramCacheNext = (m_paramCacheNext + 1) % kParamCacheCapacity;
    }
    return block;
}

ShaderProgramSpec
AnimationPackController::buildProgramSpec(const PhosphorAnimationShaders::AnimationShaderEffect& effect) const
{
    ShaderProgramSpec spec;
    spec.packId = effect.id;

    QStringList includes;
    if (!effect.sourceDir.isEmpty()) {
        includes.append(effect.sourceDir);
    }
    for (const QString& dir : m_registry.sharedIncludePaths()) {
        if (!includes.contains(dir)) {
            includes.append(dir);
        }
    }
    spec.includePaths = includes;

    const QDir effectDir(effect.sourceDir);
    if (!effect.vertexShaderPath.isEmpty()) {
        spec.vertexShaderPath = effectDir.filePath(effect.vertexShaderPath);
    } else if (usesPassthroughVertex(effect)) {
        spec.vertexSource = passthroughVertexSource();
    } else {
        QString sharedVert;
        for (const QString& dir : m_registry.sharedIncludePaths()) {
            const QString candidate = QDir(dir).filePath(QStringLiteral("animation.vert"));
            if (QFileInfo::exists(candidate)) {
                sharedVert = candidate;
                break;
            }
        }
        if (!sharedVert.isEmpty()) {
            spec.vertexShaderPath = sharedVert;
        } else {
            spec.vertexSource = defaultAnchorVertexSource();
        }
    }

    spec.fragmentShaderPath = effectDir.filePath(effect.fragmentShaderPath);
    spec.paramPreamble = PhosphorAnimationShaders::AnimationShaderRegistry::paramPreamble(effect);
    spec.entryPrologue = PhosphorAnimationShaders::AnimationShaderRegistry::animationEntryPrologue();
    spec.entryCandidates = PhosphorAnimationShaders::AnimationShaderRegistry::animationEntryCandidates();

    if (effect.isMultipass && !effect.bufferShaderPaths.isEmpty()) {
        for (const QString& bufRel : effect.bufferShaderPaths) {
            spec.bufferShaderPaths.append(effectDir.filePath(bufRel));
        }
    }
    return spec;
}

std::uint64_t AnimationPackController::requestBakePack(const QString& packId)
{
    if (!m_renderer || packId.isEmpty() || !m_registry.hasEffect(packId)) {
        return 0;
    }
    if (const auto it = m_packProgramIds.constFind(packId); it != m_packProgramIds.constEnd() && it.value() != 0) {
        return it.value();
    }
    const PhosphorAnimationShaders::AnimationShaderEffect effect = m_registry.effect(packId);
    const ShaderProgramSpec spec = buildProgramSpec(effect);
    const std::uint64_t progId = m_renderer->shaderBaker().requestCompile(spec);
    if (progId != 0) {
        m_packProgramIds.insert(packId, progId);
    }
    return progId;
}

int AnimationPackController::requestBakeAllPacks()
{
    int count = 0;
    for (const QString& id : m_registry.effectIds()) {
        if (requestBakePack(id) != 0) {
            ++count;
        }
    }
    return count;
}

void AnimationPackController::syncCompositorFlags()
{
    if (!m_compositor || !m_motion) {
        return;
    }
    const auto isPackValidForClass = [this](const QString& packId, QLatin1StringView eventClass) -> bool {
        if (packId.isEmpty() || packId == QLatin1StringView("none") || !m_registry.hasEffect(packId)) {
            return false;
        }
        return effectAppliesToClass(m_registry.effect(packId), eventClass);
    };
    const auto isConfiguredPackValid = [this, &isPackValidForClass](const QString& eventPath,
                                                                    QLatin1StringView eventClass) -> bool {
        const auto prof = m_motion->resolveShaderProfile(eventPath);
        if (prof.effectId.has_value() && isPackValidForClass(*prof.effectId, eventClass)) {
            return true;
        }
        for (const auto& [vid, ov] : m_viewRuleOverrides) {
            if (ov.excluded) {
                continue;
            }
            const auto it = ov.eventOverrides.constFind(eventPath);
            if (it != ov.eventOverrides.cend() && !it->explicitlyCleared
                && isPackValidForClass(it->effectId, eventClass)) {
                return true;
            }
        }
        return false;
    };

    m_compositor->setFocusAnimationEnabled(
        isConfiguredPackValid(PhosphorAnimation::ProfilePaths::WindowFocus, QLatin1StringView("appearance")));
    m_compositor->setHeldMoveAnimationEnabled(
        isConfiguredPackValid(PhosphorAnimation::ProfilePaths::WindowMove, QLatin1StringView("move")));
}

bool AnimationPackController::resolveReadyPack(const QString& eventPath, QLatin1StringView eventClass,
                                               const QString& defaultPackId, ResolvedPack& outPack, ViewId viewId,
                                               bool isGhost)
{
    if (!m_renderer || !m_motion) {
        return false;
    }
    if (m_compositor && m_compositor->isReducedMotion()) {
        return false;
    }
    if (viewId.isValid() && m_compositor && m_compositor->isViewAnimationsExcluded(viewId)) {
        return false;
    }

    QString effectId;
    QString presetId;
    QVariantMap paramOverrides;
    bool overriddenByRule = false;

    const ViewRuleOverrides* viewRuleOv = nullptr;
    if (viewId.isValid() && (isGhost || !m_compositor || !m_compositor->isRuleShieldedView(viewId))) {
        if (const auto vit = m_viewRuleOverrides.find(viewId); vit != m_viewRuleOverrides.end()) {
            viewRuleOv = &vit->second;
        } else if (isGhost) {
            if (const auto cit = m_closingRuleOverrides.find(viewId); cit != m_closingRuleOverrides.end()) {
                viewRuleOv = &cit->second;
            }
        }
    }
    if (viewRuleOv) {
        if (viewRuleOv->excluded) {
            return false;
        }
        const bool isolated = PhosphorAnimationShaders::shaderPathResolvesInIsolation(eventPath);
        if (isolated) {
            const auto oit = viewRuleOv->eventOverrides.constFind(eventPath);
            if (oit != viewRuleOv->eventOverrides.cend()) {
                if (oit->explicitlyCleared) {
                    return false;
                }
                effectId = oit->effectId;
                presetId = oit->presetId;
                paramOverrides = oit->params;
                overriddenByRule = true;
            }
        } else {
            for (QString p = eventPath; !p.isEmpty(); p = PhosphorAnimation::ProfilePaths::parentPath(p)) {
                const auto oit = viewRuleOv->eventOverrides.constFind(p);
                if (oit != viewRuleOv->eventOverrides.cend()) {
                    if (oit->explicitlyCleared) {
                        return false;
                    }
                    effectId = oit->effectId;
                    presetId = oit->presetId;
                    paramOverrides = oit->params;
                    overriddenByRule = true;
                    break;
                }
            }
        }
    }

    if (!overriddenByRule) {
        const auto& tree = m_motion->shaderProfileTree();
        const PhosphorAnimationShaders::ShaderProfile prof = tree.resolve(eventPath);
        effectId = prof.effectId.value_or(QString{});
        if (effectId.isEmpty() && !defaultPackId.isEmpty()) {
            // ShaderProfile::withDefaults() sets an empty string when no override exists.
            // Use defaultPackId unless an explicit override or baseline cleared effectId.
            bool explicitlyCleared = false;
            if (PhosphorAnimationShaders::shaderPathResolvesInIsolation(eventPath)) {
                explicitlyCleared = tree.directOverride(eventPath).effectId.has_value();
            } else {
                for (QString p = eventPath; !p.isEmpty(); p = PhosphorAnimation::ProfilePaths::parentPath(p)) {
                    if (tree.directOverride(p).effectId.has_value()) {
                        explicitlyCleared = true;
                        break;
                    }
                }
                if (!explicitlyCleared && tree.baseline().effectId.has_value()) {
                    explicitlyCleared = true;
                }
            }
            if (!explicitlyCleared) {
                effectId = defaultPackId;
            }
        }
        if (prof.presetId.has_value()) {
            presetId = *prof.presetId;
        }
        if (prof.parameters.has_value()) {
            paramOverrides = *prof.parameters;
        }
    }
    if (effectId.isEmpty() || effectId == QLatin1StringView("none") || !m_registry.hasEffect(effectId)) {
        return false;
    }

    const PhosphorAnimationShaders::AnimationShaderEffect effect = m_registry.effect(effectId);
    if (!effectAppliesToClass(effect, eventClass)) {
        return false;
    }

    const std::uint64_t progId = requestBakePack(effectId);
    if (progId == 0) {
        return false;
    }
    const auto baked = m_renderer->shaderBaker().lookup(progId);
    if (!baked.has_value() || baked->state != ShaderBakeState::Ready) {
        return false;
    }

    QVariantMap friendlyParams;
    if (!presetId.isEmpty()) {
        const auto presets =
            m_motion->presetStore().registry().presetsFor(PhosphorShaders::ShaderFamily::Animation, effectId);
        for (const PhosphorShaders::ShaderPreset& preset : presets) {
            if (preset.id == presetId) {
                friendlyParams = preset.params;
                break;
            }
        }
    }
    if (!paramOverrides.isEmpty()) {
        friendlyParams = PhosphorShaders::overlayPresetDeltas(friendlyParams, paramOverrides);
    }

    outPack.effect = effect;
    outPack.friendlyParams = std::move(friendlyParams);
    outPack.params = cachedParams(outPack.effect, outPack.friendlyParams, baked->generation);
    outPack.programId = progId;
    outPack.programGeneration = baked->generation;
    return true;
}

void AnimationPackController::bindPackUserTextures(const PhosphorAnimationShaders::AnimationShaderEffect& effect,
                                                   CustomShaderDrawData& outData, int maxSlots)
{
    if (!m_renderer || effect.textures.isEmpty() || maxSlots <= 0) {
        return;
    }
    const QDir effectDir(effect.sourceDir);
    const int cappedSlots = std::min(3, maxSlots);
    const int count = std::min<int>(cappedSlots, static_cast<int>(effect.textures.size()));
    for (int i = 0; i < count; ++i) {
        const auto& slot = effect.textures[i];
        const QString absPath = effectDir.filePath(slot.path);
        const QString cacheKey = absPath + QLatin1Char('|') + slot.wrap;
        const std::uint64_t handle =
            acquirePackTexture(m_renderer->userTextureCache(), m_cachedTextureHandles, cacheKey, absPath, slot.wrap);
        if (handle != 0) {
            // Declared pack textures occupy slots 1..3 (uTexture1..uTexture3).
            const std::size_t texSlot = static_cast<std::size_t>(i + 1);
            outData.userTextureHandles[texSlot] = handle;
            outData.userTextureIsCached[texSlot] = true;
        }
    }
}

void AnimationPackController::augmentDesktopSwitchPass(const Compositor& compositor, OutputFramePlan& plan)
{
    const WorkspaceStreamState& ws = compositor.workspaceStream();
    if (ws.mode != WorkspaceStreamMode::SwitchSlide) {
        return;
    }
    ResolvedPack pack;
    if (!resolveReadyPack(PhosphorAnimation::ProfilePaths::DesktopSwitch, QLatin1StringView("desktop"), QString{},
                          pack)) {
        return;
    }

    const std::uint32_t fromTargetId = plan.transitionFromTargetId;
    const std::uint32_t toTargetId = plan.transitionToTargetId;
    if (fromTargetId == 0 || toTargetId == 0) {
        return;
    }

    CustomShaderDrawData cd;
    cd.programId = pack.programId;
    cd.programGeneration = pack.programGeneration;
    cd.blendMode = CustomShaderBlendMode::OpaqueReplace;
    cd.fboExtent = CustomShaderFboExtent::Anchor;
    cd.time = ws.progress;
    cd.frame = ws.frameCounter;
    cd.legSeed = ws.legSeed;
    cd.resolution = {static_cast<float>(plan.pixelWidth), static_cast<float>(plan.pixelHeight)};
    cd.switchDelta = ws.switchDelta;
    cd.userTextureOffscreenTargets[1] = fromTargetId;
    cd.userTextureOffscreenTargets[2] = toTargetId;
    cd.needsAudio = pack.effect.useAudio;
    pack.params.applyTo(cd);

    const auto cdIdx = static_cast<std::int32_t>(plan.customShaderDraws.size());
    plan.customShaderDraws.push_back(cd);
    ++m_augmentedDrawCount;

    QuadDrawItem passItem;
    passItem.op = DrawOpKind::FullscreenTransitionPass;
    passItem.dstPixels = RectI{0, 0, plan.pixelWidth, plan.pixelHeight};
    passItem.customShaderIndex = cdIdx;
    passItem.opacity = 1.0f;
    passItem.opaque = true;

    // Replace any visible SwitchSlide OffscreenTexture tile draws with the single FullscreenTransitionPass
    // while preserving software cursor draws that follow.
    bool inserted = false;
    std::size_t write = 0;
    for (std::size_t i = 0; i < plan.draws.size(); ++i) {
        if (plan.draws[i].op == DrawOpKind::OffscreenTexture
            && (plan.draws[i].offscreenTargetId == fromTargetId || plan.draws[i].offscreenTargetId == toTargetId)) {
            if (!inserted) {
                plan.draws[write++] = passItem;
                inserted = true;
            }
            continue;
        }
        if (write != i) {
            plan.draws[write] = plan.draws[i];
        }
        ++write;
    }
    plan.draws.resize(write);
    if (!inserted) {
        plan.draws.insert(plan.draws.begin(), passItem);
    }
}

void AnimationPackController::augmentDesktopPeekPass(const Compositor& compositor, OutputFramePlan& plan)
{
    const DesktopPeekState& peek = compositor.desktopPeekState();
    if (!compositor.isDesktopPeekActive() || plan.transitionFromTargetId == 0 || plan.transitionToTargetId == 0) {
        return;
    }
    ResolvedPack pack;
    if (!resolveReadyPack(PhosphorAnimation::ProfilePaths::DesktopPeek, QLatin1StringView("desktop"), QString{},
                          pack)) {
        return;
    }

    const std::uint32_t windowsTargetId = plan.transitionFromTargetId;
    const std::uint32_t bareTargetId = plan.transitionToTargetId;

    CustomShaderDrawData cd;
    cd.programId = pack.programId;
    cd.programGeneration = pack.programGeneration;
    cd.blendMode = CustomShaderBlendMode::OpaqueReplace;
    cd.fboExtent = CustomShaderFboExtent::Anchor;
    // Hiding runs 0->1. Showing runs 1->0 over the same unswapped endpoints.
    cd.time = peek.progress;
    cd.frame = peek.frameCounter;
    cd.legSeed = peek.legSeed;
    cd.resolution = {static_cast<float>(plan.pixelWidth), static_cast<float>(plan.pixelHeight)};
    cd.userTextureOffscreenTargets[1] = windowsTargetId; // uFromDesktop
    cd.userTextureOffscreenTargets[2] = bareTargetId; // uToDesktop
    cd.needsAudio = pack.effect.useAudio;
    pack.params.applyTo(cd);

    const auto cdIdx = static_cast<std::int32_t>(plan.customShaderDraws.size());
    plan.customShaderDraws.push_back(cd);
    ++m_augmentedDrawCount;

    QuadDrawItem passItem;
    passItem.op = DrawOpKind::FullscreenTransitionPass;
    passItem.dstPixels = RectI{0, 0, plan.pixelWidth, plan.pixelHeight};
    passItem.customShaderIndex = cdIdx;
    passItem.opacity = 1.0f;
    passItem.opaque = true;

    bool inserted = false;
    std::size_t write = 0;
    for (std::size_t i = 0; i < plan.draws.size(); ++i) {
        if (plan.draws[i].op == DrawOpKind::OffscreenTexture
            && (plan.draws[i].offscreenTargetId == bareTargetId
                || plan.draws[i].offscreenTargetId == windowsTargetId)) {
            if (!inserted) {
                plan.draws[write++] = passItem;
                inserted = true;
            }
            continue;
        }
        if (write != i) {
            plan.draws[write] = plan.draws[i];
        }
        ++write;
    }
    plan.draws.resize(write);
    if (!inserted) {
        plan.draws.insert(plan.draws.begin(), passItem);
    }
}

void AnimationPackController::augmentStripScrollPass(const Compositor& compositor, FramePlan& framePlan,
                                                     OutputFramePlan& plan)
{
    const StripScrollState* const ss = compositor.activeStripScrollForOutput(plan.output);
    if (!ss || plan.transitionFromTargetId == 0 || plan.transitionToTargetId == 0) {
        return;
    }
    ResolvedPack pack;
    if (!resolveReadyPack(PhosphorAnimation::ProfilePaths::ScrollingView, QLatin1StringView("strip"), QString{},
                          pack)) {
        return;
    }

    const std::uint32_t stripTargetId = plan.transitionFromTargetId;
    const std::uint32_t belowTargetId = plan.transitionToTargetId;
    std::size_t stripDrawIdx = plan.draws.size();
    for (std::size_t i = 0; i < plan.draws.size(); ++i) {
        if (plan.draws[i].op == DrawOpKind::OffscreenTexture && plan.draws[i].offscreenTargetId == stripTargetId) {
            stripDrawIdx = i;
            break;
        }
    }
    if (stripDrawIdx >= plan.draws.size()) {
        return;
    }

    const double effScale = (std::isfinite(plan.scale) && plan.scale > 0.01) ? plan.scale : 1.0;
    const float offDev = static_cast<float>(ss->offsetLogicalPx * effScale);
    const float velDev = static_cast<float>(ss->velocityLogicalPxPerSec * effScale);
    const float axisExtent =
        static_cast<float>(std::max<std::int32_t>(1, ss->verticalAxis ? plan.pixelHeight : plan.pixelWidth));

    const RectI outLogical = outputLogicalBounds(compositor, plan.output, plan);
    std::array<float, 4> stripRectDev{0.0f, 0.0f, static_cast<float>(plan.pixelWidth),
                                      static_cast<float>(plan.pixelHeight)};
    if (!ss->workAreaLogical.isEmpty()) {
        stripRectDev = {
            static_cast<float>((ss->workAreaLogical.x - outLogical.x) * effScale),
            static_cast<float>((ss->workAreaLogical.y - outLogical.y) * effScale),
            static_cast<float>(ss->workAreaLogical.width * effScale),
            static_cast<float>(ss->workAreaLogical.height * effScale),
        };
    }

    CustomShaderDrawData cd;
    cd.programId = pack.programId;
    cd.programGeneration = pack.programGeneration;
    cd.blendMode = CustomShaderBlendMode::OpaqueReplace;
    cd.fboExtent = CustomShaderFboExtent::Anchor;
    cd.time = ss->timeSeconds;
    cd.frame = ss->frameCounter;
    cd.legSeed = ss->legSeed;
    cd.resolution = {static_cast<float>(plan.pixelWidth), static_cast<float>(plan.pixelHeight)};
    cd.stripAxis = ss->verticalAxis ? std::array<float, 2>{0.0f, 1.0f} : std::array<float, 2>{1.0f, 0.0f};
    cd.stripMotion = {offDev, velDev, offDev / axisExtent, velDev / axisExtent};
    cd.stripRect = stripRectDev;
    cd.userTextureOffscreenTargets[1] = stripTargetId; // uStrip
    cd.userTextureOffscreenTargets[2] = belowTargetId; // uBelow
    cd.needsAudio = pack.effect.useAudio;
    pack.params.applyTo(cd);

    const auto cdIdx = static_cast<std::int32_t>(plan.customShaderDraws.size());
    plan.customShaderDraws.push_back(cd);
    ++m_augmentedDrawCount;

    const RectI fullPx{0, 0, plan.pixelWidth, plan.pixelHeight};

    // strip_transition.glsl already composites pack output over uBelow via stripComposite().
    QuadDrawItem passItem;
    passItem.op = DrawOpKind::FullscreenTransitionPass;
    passItem.dstPixels = fullPx;
    passItem.customShaderIndex = cdIdx;
    passItem.opacity = 1.0f;
    passItem.opaque = true;

    plan.draws[stripDrawIdx] = passItem;

    // The two pictures go only to the pack, so they get the encoding that a pack reads. Else each needs a second
    // render target of this size for the conversion.
    for (OffscreenPassPlan& pass : framePlan.offscreenPasses) {
        if ((pass.targetId == stripTargetId || pass.targetId == belowTargetId) && pass.colors == PassColors::Scene) {
            pass.colors = PassColors::ExtendedSrgb;
        }
    }
}

void AnimationPackController::augmentWindowAndGhostDraws(const Compositor& compositor, OutputFramePlan& plan)
{
    const RectI fullPx{0, 0, plan.pixelWidth, plan.pixelHeight};
    const auto expandDamageToFullOutput = [&]() {
        if (fullPx.isEmpty()) {
            return;
        }
        plan.renderDamagePx.clear();
        plan.renderDamagePx.add(fullPx);
        plan.fbDamageClipsPx.clear();
        plan.fbDamageClipsPx.add(fullPx);
        plan.clearDamagePx.clear();
        plan.clearDamagePx.add(fullPx);
        plan.needsBackgroundClear = true;
    };

    const RectI outLogical = outputLogicalBounds(compositor, plan.output, plan);
    // The first frame without a surface-extent draw repaints the whole output. The damage also goes to the ring: the
    // buffer of the last frame with the pack has no damage yet, and it would keep the pixels of the pack.
    const auto repaintAfterSurfaceExtentDraw = [&]() {
        if (!m_outputsWithSurfaceExtentDraw.remove(plan.output.raw)) {
            return;
        }
        expandDamageToFullOutput();
        if (m_compositor) {
            m_compositor->damageGlobalRect(outLogical);
        }
    };

    if (plan.draws.empty()) {
        repaintAfterSurfaceExtentDraw();
        return;
    }

    // Track upgraded draw indices and views so we suppress static sibling chrome and snapshots.
    std::vector<ViewId> handledViews;
    std::vector<std::size_t> upgradedDrawIndices;
    bool hasSurfaceExtentDraw = false;
    auto viewHandled = [&](ViewId vid) {
        return std::find(handledViews.begin(), handledViews.end(), vid) != handledViews.end();
    };

    for (std::size_t i = 0; i < plan.draws.size(); ++i) {
        QuadDrawItem& item = plan.draws[i];
        if (!item.node.isValid()) {
            continue;
        }
        const NodeHot* const nh = compositor.scene().hot(item.node);
        if (!nh) {
            continue;
        }

        // 1. Detached close/minimize ghosts (NodeKind::Snapshot with valid GhostId).
        if (nh->kind == NodeKind::Snapshot && nh->ghost.isValid()) {
            const GhostHot* const gh = compositor.activeGhost(nh->ghost);
            if (!gh || gh->snapshotTextureId == 0) {
                continue;
            }
            const QString evPath = (gh->kind == GhostKind::Minimize) ? PhosphorAnimation::ProfilePaths::WindowMinimize
                                                                     : PhosphorAnimation::ProfilePaths::WindowClose;
            const QString defaultPack = (gh->kind == GhostKind::Close) ? defaultOpenClosePackId() : QString{};
            ResolvedPack pack;
            if (!resolveReadyPack(evPath, QLatin1StringView("appearance"), defaultPack, pack, gh->sourceView,
                                  /*isGhost=*/true)) {
                continue;
            }
            CustomShaderDrawData cd;
            cd.programId = pack.programId;
            cd.programGeneration = pack.programGeneration;
            cd.fboExtent =
                (pack.effect.fboExtentKind == PhosphorAnimationShaders::AnimationShaderEffect::FboExtentKind::Surface)
                ? CustomShaderFboExtent::Surface
                : CustomShaderFboExtent::Anchor;
            cd.gridSubdivisions = clampPackGridSubdivisions(pack.effect.geometryGridSubdivisions);
            cd.blendMode = CustomShaderBlendMode::PremultipliedAlpha;
            cd.isReversed = gh->isReversed;
            cd.time = gh->shaderTime();
            cd.frame = gh->frameCounter;
            cd.legSeed = gh->legSeed;
            cd.windowOpacity = std::clamp(gh->fromOpacity, 0.0f, 1.0f);
            cd.surfaceOpacity = 1.0f;
            cd.sourceTextureId = gh->snapshotTextureId;
            cd.needsAudio = pack.effect.useAudio;
            if (!gh->iconRect.isEmpty()) {
                cd.iconRect = {static_cast<float>(gh->iconRect.x), static_cast<float>(gh->iconRect.y),
                               static_cast<float>(gh->iconRect.width), static_cast<float>(gh->iconRect.height)};
            }
            // Custom vertex stages on the UBO branch (genie, phosphor-siphon) pass texCoord straight to cuv.
            // Use the full ghost canvas as the anchor so iAnchorRectInTexture stays identity.
            const bool customGridVert = cd.gridSubdivisions > 1 && !pack.effect.vertexShaderPath.isEmpty();
            const RectI ghostAnchor = (customGridVert && !gh->canvasRect.isEmpty()) ? gh->canvasRect : gh->frameRect;
            const RectI dstPx = cd.populateExtentGeometry(ghostAnchor, outLogical, plan.pixelWidth, plan.pixelHeight,
                                                          plan.scale, gh->canvasRect);
            bindPackUserTextures(pack.effect, cd);
            pack.params.applyTo(cd);

            const auto cdIdx = static_cast<std::int32_t>(plan.customShaderDraws.size());
            plan.customShaderDraws.push_back(cd);
            ++m_augmentedDrawCount;
            if (cd.fboExtent == CustomShaderFboExtent::Surface) {
                hasSurfaceExtentDraw = true;
            }
            item.op = DrawOpKind::CustomShaderQuad;
            item.dstPixels = dstPx;
            item.customShaderIndex = cdIdx;
            item.opacity = 1.0f;
            item.opaque = false;
            continue;
        }

        // 2. Live views on the draw of their main surface.
        const ViewId vid = nh->view.isValid()
            ? nh->view
            : (item.surface.isValid() ? compositor.viewIdFromSurface(item.surface) : ViewId{});
        if (!vid.isValid() || viewHandled(vid)) {
            continue;
        }
        if (item.op != DrawOpKind::TexturedSurface && item.op != DrawOpKind::WobblySurface) {
            continue;
        }
        const ViewHot* const vh = compositor.views().hot(vid);
        if (!vh || vh->geometry.isEmpty() || (vh->surface.isValid() && item.surface != vh->surface)) {
            continue;
        }
        // The draw holds the whole surface texture, so the quad covers the surface rect and the anchor is the frame.
        // Client shadows make the surface larger than the frame. Subsurfaces outside it make the frame larger.
        const RectI surfaceCanvas = compositor.viewSurfaceTextureRect(vid, vh->geometry);

        // 2a. Held interactive drag (window.movement.move: wobble, phosphor-vortex).
        if (const HeldMoveState* const hm = compositor.activeHeldMoveForView(vid)) {
            ResolvedPack pack;
            if (resolveReadyPack(PhosphorAnimation::ProfilePaths::WindowMove, QLatin1StringView("move"), QString{},
                                 pack, vid)) {
                CustomShaderDrawData cd;
                cd.programId = pack.programId;
                cd.programGeneration = pack.programGeneration;
                cd.fboExtent = (pack.effect.fboExtentKind
                                == PhosphorAnimationShaders::AnimationShaderEffect::FboExtentKind::Surface)
                    ? CustomShaderFboExtent::Surface
                    : CustomShaderFboExtent::Anchor;
                cd.gridSubdivisions = clampPackGridSubdivisions(pack.effect.geometryGridSubdivisions);
                cd.blendMode = CustomShaderBlendMode::PremultipliedAlpha;
                cd.time = hm->progress;
                cd.frame = hm->frameCounter;
                cd.legSeed = hm->legSeed;
                cd.windowOpacity = vh->opacity;
                cd.surfaceOpacity = 1.0f;
                cd.surfaceFocused = (compositor.activeView() == vid);
                cd.mouse = {hm->pointerLocalX, hm->pointerLocalY, hm->pointerNormX, hm->pointerNormY};
                cd.moveTrail = hm->moveTrail;
                cd.moveMesh = hm->moveMesh;
                cd.needsAudio = pack.effect.useAudio;
                const RectI dstPx = cd.populateExtentGeometry(vh->geometry, outLogical, plan.pixelWidth,
                                                              plan.pixelHeight, plan.scale, surfaceCanvas);
                bindPackUserTextures(pack.effect, cd);
                pack.params.applyTo(cd);

                const auto cdIdx = static_cast<std::int32_t>(plan.customShaderDraws.size());
                plan.customShaderDraws.push_back(cd);
                ++m_augmentedDrawCount;
                if (cd.fboExtent == CustomShaderFboExtent::Surface) {
                    hasSurfaceExtentDraw = true;
                }
                item.op = DrawOpKind::CustomShaderQuad;
                item.dstPixels = dstPx;
                item.customShaderIndex = cdIdx;
                item.opacity = 1.0f;
                item.opaque = false;
                upgradedDrawIndices.push_back(i);
                handledViews.push_back(vid);
                continue;
            }
        }

        // 2b. Scrolling tab switch (scrolling.tabSwitch: 8 tab packs).
        if (const TabSwitchState* const ts = compositor.activeTabSwitchForView(vid)) {
            ResolvedPack pack;
            if (resolveReadyPack(PhosphorAnimation::ProfilePaths::ScrollingTabSwitch, QLatin1StringView("tab"),
                                 QString{}, pack, vid)) {
                CustomShaderDrawData cd;
                cd.programId = pack.programId;
                cd.programGeneration = pack.programGeneration;
                cd.fboExtent = (pack.effect.fboExtentKind
                                == PhosphorAnimationShaders::AnimationShaderEffect::FboExtentKind::Surface)
                    ? CustomShaderFboExtent::Surface
                    : CustomShaderFboExtent::Anchor;
                cd.gridSubdivisions = clampPackGridSubdivisions(pack.effect.geometryGridSubdivisions);
                cd.blendMode = CustomShaderBlendMode::PremultipliedAlpha;
                cd.isReversed = ts->reversed;
                cd.time = ts->progress;
                cd.frame = ts->frameCounter;
                cd.legSeed = ts->legSeed;
                cd.windowOpacity = vh->opacity;
                cd.oldWindowOpacity = ts->oldWindowOpacity;
                cd.hasOldWindow = (ts->oldSnapshotTextureId != 0);
                cd.surfaceOpacity = 1.0f;
                cd.surfaceFocused = (compositor.activeView() == vid);
                cd.needsAudio = pack.effect.useAudio;
                bindPackUserTextures(pack.effect, cd, 2);
                if (ts->oldSnapshotTextureId != 0) {
                    // old_content.glsl aliases uOldWindow to uTexture3 (slot 3).
                    cd.userTextureHandles[3] = ts->oldSnapshotTextureId;
                    cd.userTextureIsCached[3] = false;
                    // The outgoing tab's frame inside its own snapshot canvas.
                    const RectI& f = ts->frameRect;
                    const RectI& c = ts->canvasRect.isEmpty() ? ts->frameRect : ts->canvasRect;
                    cd.setOldAnchorFromCanvas(f.width, f.height, f.x - c.x, f.y - c.y,
                                              static_cast<std::int32_t>(c.right64() - f.right64()),
                                              static_cast<std::int32_t>(c.bottom64() - f.bottom64()));
                }
                const RectI dstPx = cd.populateExtentGeometry(vh->geometry, outLogical, plan.pixelWidth,
                                                              plan.pixelHeight, plan.scale, surfaceCanvas);
                pack.params.applyTo(cd);

                const auto cdIdx = static_cast<std::int32_t>(plan.customShaderDraws.size());
                plan.customShaderDraws.push_back(cd);
                ++m_augmentedDrawCount;
                if (cd.fboExtent == CustomShaderFboExtent::Surface) {
                    hasSurfaceExtentDraw = true;
                }
                item.op = DrawOpKind::CustomShaderQuad;
                item.dstPixels = dstPx;
                item.customShaderIndex = cdIdx;
                item.opacity = 1.0f;
                item.opaque = false;
                upgradedDrawIndices.push_back(i);
                handledViews.push_back(vid);
                continue;
            }
        }

        // 2c. Geometry morph (window.movement.{placeIn,placeOut,layoutSwitch}, default window-morph).
        if (const LayoutCrossfadeState* const cf = compositor.activeLayoutCrossfadeForView(vid)) {
            ResolvedPack pack;
            const bool packReady = resolveReadyPack(geometryEventPath(cf->kind), QLatin1StringView("geometry"),
                                                    QStringLiteral("window-morph"), pack, vid);
            if (m_compositor) {
                m_compositor->setLayoutCrossfadeDrawnByPack(vid, packReady);
            }
            if (packReady) {
                CustomShaderDrawData cd;
                cd.programId = pack.programId;
                cd.programGeneration = pack.programGeneration;
                cd.fboExtent = (pack.effect.fboExtentKind
                                == PhosphorAnimationShaders::AnimationShaderEffect::FboExtentKind::Surface)
                    ? CustomShaderFboExtent::Surface
                    : CustomShaderFboExtent::Anchor;
                cd.gridSubdivisions = clampPackGridSubdivisions(pack.effect.geometryGridSubdivisions);
                cd.blendMode = CustomShaderBlendMode::PremultipliedAlpha;
                cd.time = cf->progress;
                cd.frame = cf->frameCounter;
                cd.legSeed = cf->legSeed;
                cd.windowOpacity = vh->opacity;
                cd.oldWindowOpacity = cf->oldWindowOpacity;
                cd.hasOldWindow = (cf->snapshotTextureId != 0);
                cd.surfaceOpacity = 1.0f;
                cd.surfaceFocused = (compositor.activeView() == vid);
                cd.fromRect = {static_cast<float>(cf->fromRect.x), static_cast<float>(cf->fromRect.y),
                               static_cast<float>(cf->fromRect.width), static_cast<float>(cf->fromRect.height)};
                const RectI end = cf->pathEnd();
                cd.toRect = {static_cast<float>(end.x), static_cast<float>(end.y), static_cast<float>(end.width),
                             static_cast<float>(end.height)};
                cd.needsAudio = pack.effect.useAudio;
                bindPackUserTextures(pack.effect, cd, 2);
                if (cf->snapshotTextureId != 0) {
                    cd.userTextureHandles[3] = cf->snapshotTextureId;
                    cd.userTextureIsCached[3] = false;
                    // The old frame inside the canvas of its snapshot.
                    const double cardW = cf->contentWidth / cf->shownShareX;
                    const double cardH = cf->contentHeight / cf->shownShareY;
                    cd.setOldAnchorFromCanvas(cardW, cardH, cf->canvasLeft, cf->canvasTop,
                                              cf->canvasRight + cf->contentWidth - cardW,
                                              cf->canvasBottom + cf->contentHeight - cardH);
                }
                // The packs move the window from its place at the end of the path, so the quad is there.
                const RectI dstPx = cd.populateExtentGeometry(end, outLogical, plan.pixelWidth, plan.pixelHeight,
                                                              plan.scale, compositor.morphTexture(*cf));
                pack.params.applyTo(cd);

                const auto cdIdx = static_cast<std::int32_t>(plan.customShaderDraws.size());
                plan.customShaderDraws.push_back(cd);
                ++m_augmentedDrawCount;
                if (cd.fboExtent == CustomShaderFboExtent::Surface) {
                    hasSurfaceExtentDraw = true;
                }
                item.op = DrawOpKind::CustomShaderQuad;
                item.dstPixels = dstPx;
                item.customShaderIndex = cdIdx;
                item.opacity = 1.0f;
                item.opaque = false;
                upgradedDrawIndices.push_back(i);
                handledViews.push_back(vid);
                continue;
            }
        }

        // 2d. Live appearance legs (open, unminimize, paint-retained minimize, focus).
        if (const Transform2DState* const tr = compositor.activeTransform2DForView(vid)) {
            const QString defaultPack =
                (tr->kind == TransformAnimationKind::Open) ? defaultOpenClosePackId() : QString{};
            ResolvedPack pack;
            if (resolveReadyPack(appearanceEventPath(tr->kind), QLatin1StringView("appearance"), defaultPack, pack,
                                 vid)) {
                CustomShaderDrawData cd;
                cd.programId = pack.programId;
                cd.programGeneration = pack.programGeneration;
                cd.fboExtent = (pack.effect.fboExtentKind
                                == PhosphorAnimationShaders::AnimationShaderEffect::FboExtentKind::Surface)
                    ? CustomShaderFboExtent::Surface
                    : CustomShaderFboExtent::Anchor;
                cd.gridSubdivisions = clampPackGridSubdivisions(pack.effect.geometryGridSubdivisions);
                cd.blendMode = CustomShaderBlendMode::PremultipliedAlpha;
                cd.isReversed = tr->isReversed;
                cd.time = tr->shaderTime();
                cd.frame = tr->frameCounter;
                cd.legSeed = tr->legSeed;
                cd.windowOpacity = vh->opacity;
                cd.surfaceOpacity = 1.0f;
                cd.surfaceFocused = (compositor.activeView() == vid);
                cd.needsAudio = pack.effect.useAudio;
                if (!tr->iconRect.isEmpty()) {
                    cd.iconRect = {static_cast<float>(tr->iconRect.x), static_cast<float>(tr->iconRect.y),
                                   static_cast<float>(tr->iconRect.width), static_cast<float>(tr->iconRect.height)};
                }
                const RectI dstPx = cd.populateExtentGeometry(vh->geometry, outLogical, plan.pixelWidth,
                                                              plan.pixelHeight, plan.scale, surfaceCanvas);
                bindPackUserTextures(pack.effect, cd);
                pack.params.applyTo(cd);

                const auto cdIdx = static_cast<std::int32_t>(plan.customShaderDraws.size());
                plan.customShaderDraws.push_back(cd);
                ++m_augmentedDrawCount;
                if (cd.fboExtent == CustomShaderFboExtent::Surface) {
                    hasSurfaceExtentDraw = true;
                }
                item.op = DrawOpKind::CustomShaderQuad;
                item.dstPixels = dstPx;
                item.customShaderIndex = cdIdx;
                item.opacity = 1.0f;
                item.opaque = false;
                upgradedDrawIndices.push_back(i);
                handledViews.push_back(vid);
                continue;
            }
        }
    }

    // Suppress static sibling draws (fallback snapshot, SSD chrome, blur backdrop, child subsurfaces)
    // for any view upgraded to a live CustomShaderQuad.
    if (!handledViews.empty()) {
        std::size_t write = 0;
        for (std::size_t i = 0; i < plan.draws.size(); ++i) {
            bool drop = false;
            const bool isUpgraded =
                std::find(upgradedDrawIndices.begin(), upgradedDrawIndices.end(), i) != upgradedDrawIndices.end();
            if (!isUpgraded) {
                ViewId ownerView;
                const QuadDrawItem& cur = plan.draws[i];
                if (cur.node.isValid()) {
                    if (const NodeHot* const nh = compositor.scene().hot(cur.node)) {
                        if (nh->view.isValid()) {
                            ownerView = nh->view;
                        } else if (cur.surface.isValid()) {
                            ownerView = compositor.viewIdFromSurface(cur.surface);
                        } else {
                            NodeId p = nh->parent;
                            while (p.isValid()) {
                                const NodeHot* const ph = compositor.scene().hot(p);
                                if (!ph) {
                                    break;
                                }
                                if (ph->view.isValid()) {
                                    ownerView = ph->view;
                                    break;
                                }
                                p = ph->parent;
                            }
                        }
                    }
                }
                if (ownerView.isValid() && viewHandled(ownerView)) {
                    drop = true;
                }
            }
            if (!drop) {
                if (write != i) {
                    plan.draws[write] = plan.draws[i];
                }
                ++write;
            }
        }
        plan.draws.resize(write);
    }

    if (hasSurfaceExtentDraw) {
        expandDamageToFullOutput();
        m_outputsWithSurfaceExtentDraw.insert(plan.output.raw);
        if (m_compositor) {
            m_compositor->damageGlobalRect(outLogical);
        }
    } else {
        repaintAfterSurfaceExtentDraw();
    }
}

void AnimationPackController::augmentOutputPlan(const Compositor& compositor, FramePlan& framePlan,
                                                OutputFramePlan& plan)
{
    PHOSPHOR_ZONE_SCOPED_N("AnimationPackController::augmentOutputPlan");
    if (!m_renderer || !m_motion) {
        return;
    }
    pruneClosingRuleOverrides(compositor);
    if (compositor.isWorkspaceStreamActiveForOutput(plan.output)) {
        m_outputsWithSurfaceExtentDraw.remove(plan.output.raw);
        augmentDesktopSwitchPass(compositor, plan);
        return;
    }
    if (compositor.isDesktopPeekActive()) {
        m_outputsWithSurfaceExtentDraw.remove(plan.output.raw);
        augmentDesktopPeekPass(compositor, plan);
        return;
    }
    if (compositor.activeStripScrollForOutput(plan.output) != nullptr) {
        m_outputsWithSurfaceExtentDraw.remove(plan.output.raw);
        augmentStripScrollPass(compositor, framePlan, plan);
        return;
    }
    augmentWindowAndGhostDraws(compositor, plan);
}

void AnimationPackController::handleFramePlanStage(void* userData, const Compositor& compositor, FramePlan& framePlan,
                                                   OutputFramePlan& plan)
{
    if (auto* self = static_cast<AnimationPackController*>(userData)) {
        self->augmentOutputPlan(compositor, framePlan, plan);
    }
}

} // namespace Phosphor
