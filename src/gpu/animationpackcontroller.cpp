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
        return oh->logicalGeometry.translated(-plan.windowShiftX, -plan.windowShiftY);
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
    m_renderer->setPackDrawsCallbacks(&AnimationPackController::handlePackDrawsView,
                                      &AnimationPackController::handlePackDrawsMorph,
                                      &AnimationPackController::handlePackDrawsTabSwitch, this);
    seedAnimationPresets();
    syncCompositorFlags();
    if (m_registry.hasEffect(defaultOpenClosePackId())) {
        (void)requestBakePack(defaultOpenClosePackId());
    }
}

void AnimationPackController::detach()
{
    if (m_renderer) {
        m_renderer->setPackDrawsCallbacks(nullptr, nullptr, nullptr, nullptr);
        if (m_passStageId != 0) {
            (void)m_renderer->removePassStage(m_passStageId);
        }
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
    m_rulePacks.clear();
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
            updateTrackingFlags();
        }
        return;
    }
    if (const auto it = m_viewRuleOverrides.find(viewId); it != m_viewRuleOverrides.end() && it->second == overrides) {
        return;
    }
    m_viewRuleOverrides[viewId] = std::move(overrides);
    updateTrackingFlags();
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
    updateTrackingFlags();
}

void AnimationPackController::setRulePacks(QSet<QString> packIds)
{
    m_rulePacks = std::move(packIds);
    for (const QString& packId : std::as_const(m_rulePacks)) {
        (void)requestBakePack(packId);
    }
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
    updateTrackingFlags();
    bakeChosenPacks();
}

void AnimationPackController::updateTrackingFlags()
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

void AnimationPackController::bakeChosenPacks()
{
    struct Event
    {
        const QString& path;
        QLatin1StringView eventClass;
        QString defaultPackId;
    };
    namespace Paths = PhosphorAnimation::ProfilePaths;
    const QLatin1StringView appearance("appearance");
    const QLatin1StringView geometry("geometry");
    const QLatin1StringView desktop("desktop");
    const QString windowMorph = QStringLiteral("window-morph");
    const std::array events{
        Event{Paths::WindowOpen, appearance, defaultOpenClosePackId()},
        Event{Paths::WindowClose, appearance, defaultOpenClosePackId()},
        Event{Paths::WindowMinimize, appearance, {}},
        Event{Paths::WindowFocus, appearance, {}},
        Event{Paths::WindowMove, QLatin1StringView("move"), {}},
        Event{Paths::WindowPlaceIn, geometry, windowMorph},
        Event{Paths::WindowPlaceOut, geometry, windowMorph},
        Event{Paths::WindowLayoutSwitch, geometry, windowMorph},
        Event{Paths::ScrollingTabSwitch, QLatin1StringView("tab"), {}},
        Event{Paths::ScrollingView, QLatin1StringView("strip"), {}},
        Event{Paths::DesktopSwitch, desktop, {}},
        Event{Paths::DesktopPeek, desktop, {}},
    };
    for (const Event& event : events) {
        if (const auto choice = choosePack(event.path, event.eventClass, event.defaultPackId, {}, false)) {
            (void)requestBakePack(choice->effectId);
        }
    }
    for (const QString& packId : std::as_const(m_rulePacks)) {
        (void)requestBakePack(packId);
    }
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
    const std::optional<PackChoice> choice = choosePack(eventPath, eventClass, defaultPackId, viewId, isGhost);
    if (!choice) {
        return false;
    }
    const PhosphorAnimationShaders::AnimationShaderEffect effect = m_registry.effect(choice->effectId);

    const std::uint64_t progId = requestBakePack(choice->effectId);
    if (progId == 0) {
        return false;
    }
    const auto baked = m_renderer->shaderBaker().lookup(progId);
    if (!baked.has_value() || baked->state != ShaderBakeState::Ready) {
        return false;
    }

    QVariantMap friendlyParams;
    if (!choice->presetId.isEmpty()) {
        const auto presets =
            m_motion->presetStore().registry().presetsFor(PhosphorShaders::ShaderFamily::Animation, choice->effectId);
        for (const PhosphorShaders::ShaderPreset& preset : presets) {
            if (preset.id == choice->presetId) {
                friendlyParams = preset.params;
                break;
            }
        }
    }
    if (!choice->parameters.isEmpty()) {
        friendlyParams = PhosphorShaders::overlayPresetDeltas(friendlyParams, choice->parameters);
    }

    outPack.effect = effect;
    outPack.friendlyParams = std::move(friendlyParams);
    outPack.params = cachedParams(outPack.effect, outPack.friendlyParams, baked->generation);
    outPack.programId = progId;
    outPack.programGeneration = baked->generation;
    return true;
}

std::optional<AnimationPackController::PackChoice>
AnimationPackController::choosePack(const QString& eventPath, QLatin1StringView eventClass,
                                    const QString& defaultPackId, ViewId viewId, bool isGhost) const
{
    if (!m_motion) {
        return std::nullopt;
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
            return std::nullopt;
        }
        const bool isolated = PhosphorAnimationShaders::shaderPathResolvesInIsolation(eventPath);
        if (isolated) {
            const auto oit = viewRuleOv->eventOverrides.constFind(eventPath);
            if (oit != viewRuleOv->eventOverrides.cend()) {
                if (oit->explicitlyCleared) {
                    return std::nullopt;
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
                        return std::nullopt;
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
        return std::nullopt;
    }

    if (!effectAppliesToClass(m_registry.effect(effectId), eventClass)) {
        return std::nullopt;
    }
    return PackChoice{.effectId = effectId, .presetId = presetId, .parameters = paramOverrides};
}

AnimationPackController::LiveLeg AnimationPackController::resolveLiveLeg(const Compositor& compositor, ViewId viewId,
                                                                         ResolvedPack& outPack)
{
    // Held interactive drag (window.movement.move: wobble, phosphor-vortex).
    if (compositor.activeHeldMoveForView(viewId)
        && resolveReadyPack(PhosphorAnimation::ProfilePaths::WindowMove, QLatin1StringView("move"), QString{}, outPack,
                            viewId)) {
        return LiveLeg::HeldMove;
    }
    // Scrolling tab switch (scrolling.tabSwitch: 8 tab packs).
    if (compositor.activeTabSwitchForView(viewId)
        && resolveReadyPack(PhosphorAnimation::ProfilePaths::ScrollingTabSwitch, QLatin1StringView("tab"), QString{},
                            outPack, viewId)) {
        return LiveLeg::TabSwitch;
    }
    // Geometry morph (window.movement.{placeIn,placeOut,layoutSwitch}, default window-morph).
    if (const LayoutCrossfadeState* const cf = compositor.activeLayoutCrossfadeForView(viewId); cf
        && resolveReadyPack(geometryEventPath(cf->kind), QLatin1StringView("geometry"), QStringLiteral("window-morph"),
                            outPack, viewId)) {
        return LiveLeg::Morph;
    }
    // Live appearance legs (open, unminimize, paint-retained minimize, focus).
    if (const Transform2DState* const tr = compositor.activeTransform2DForView(viewId); tr
        && resolveReadyPack(appearanceEventPath(tr->kind), QLatin1StringView("appearance"),
                            tr->kind == TransformAnimationKind::Open ? defaultOpenClosePackId() : QString{}, outPack,
                            viewId)) {
        return LiveLeg::Transform;
    }
    return LiveLeg::None;
}

PackDraw AnimationPackController::drawsView(const Compositor& compositor, ViewId viewId)
{
    if (!m_renderer || !m_motion) {
        return PackDraw::None;
    }
    const ViewHot* const vh = compositor.views().hot(viewId);
    if (!vh || vh->geometry.isEmpty() || !vh->surface.isValid()) {
        return PackDraw::None;
    }
    // A tilted window is not a flat draw that a pack can take over.
    if (const Transform3DState* const tilt = compositor.activeTransform3DForView(viewId); tilt && !tilt->isIdentity()) {
        return PackDraw::None;
    }
    ResolvedPack pack;
    switch (resolveLiveLeg(compositor, viewId, pack)) {
    case LiveLeg::None:
        return PackDraw::None;
    case LiveLeg::Morph:
        return PackDraw::Morph;
    case LiveLeg::TabSwitch:
        return PackDraw::TabSwitch;
    default:
        return PackDraw::Other;
    }
}

PackDraw AnimationPackController::handlePackDrawsView(void* userData, const Compositor& compositor, ViewId viewId)
{
    auto* const self = static_cast<AnimationPackController*>(userData);
    return self ? self->drawsView(compositor, viewId) : PackDraw::None;
}

bool AnimationPackController::handlePackDrawsMorph(void* userData, const Compositor& compositor, ViewId viewId,
                                                   LayoutCrossfadeKind kind)
{
    auto* const self = static_cast<AnimationPackController*>(userData);
    const Transform3DState* const tilt = compositor.activeTransform3DForView(viewId);
    ResolvedPack pack;
    return self && !(tilt && !tilt->isIdentity())
        && self->resolveReadyPack(geometryEventPath(kind), QLatin1StringView("geometry"),
                                  QStringLiteral("window-morph"), pack, viewId);
}

bool AnimationPackController::handlePackDrawsTabSwitch(void* userData, const Compositor& compositor, ViewId viewId)
{
    auto* const self = static_cast<AnimationPackController*>(userData);
    const Transform3DState* const tilt = compositor.activeTransform3DForView(viewId);
    ResolvedPack pack;
    return self && !(tilt && !tilt->isIdentity())
        && self->resolveReadyPack(PhosphorAnimation::ProfilePaths::ScrollingTabSwitch, QLatin1StringView("tab"),
                                  QString{}, pack, viewId);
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

namespace {

/// Adds a pass with the part @p part of the picture @p targetId. Returns its target, or 0 without such a picture.
std::uint32_t addPartPass(FramePlan& framePlan, std::uint32_t targetId, const RectI& part)
{
    const auto whole = std::ranges::find(framePlan.offscreenPasses, targetId, &OffscreenPassPlan::targetId);
    if (whole == framePlan.offscreenPasses.end() || whole->pixelWidth <= 0 || whole->pixelHeight <= 0) {
        return 0;
    }
    OffscreenPassPlan pass(framePlan.offscreenPasses.get_allocator().resource());
    pass.output = whole->output;
    pass.stageKind = PassStageKind::Animation;
    pass.colors = whole->colors;
    pass.colorOutput = whole->colorOutput;
    pass.hasCoverageAlpha = whole->hasCoverageAlpha;
    pass.scale = whole->scale;
    pass.targetId = framePlan.nextStageTargetId();
    pass.pixelWidth = part.width;
    pass.pixelHeight = part.height;
    QuadDrawItem copy;
    copy.op = DrawOpKind::OffscreenTexture;
    copy.offscreenTargetId = targetId;
    copy.dstPixels = RectI{0, 0, part.width, part.height};
    const auto width = static_cast<float>(whole->pixelWidth);
    const auto height = static_cast<float>(whole->pixelHeight);
    copy.srcUv = {static_cast<float>(part.x) / width, static_cast<float>(part.y) / height,
                  static_cast<float>(part.right()) / width, static_cast<float>(part.bottom()) / height};
    copy.opacity = 1.0f;
    copy.opaque = false; // An opaque draw has no alpha, and the pack needs the coverage of the windows.
    pass.draws.push_back(copy);
    framePlan.offscreenPasses.push_back(std::move(pass));
    return framePlan.offscreenPasses.back().targetId;
}

} // namespace

void AnimationPackController::augmentStripScrollPass(const Compositor& compositor, FramePlan& framePlan,
                                                     OutputFramePlan& plan)
{
    if (compositor.activeStripScrollForOutput(plan.output) == nullptr || plan.transitionFromTargetId == 0
        || plan.transitionToTargetId == 0) {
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
    const RectI outLogical = outputLogicalBounds(compositor, plan.output, plan);
    const RectI fullPx{0, 0, plan.pixelWidth, plan.pixelHeight};
    std::size_t next = stripDrawIdx;
    for (const StripScrollState& strip : compositor.stripScrollStates()) {
        if (strip.output != plan.output || !strip.active) {
            continue;
        }
        // A pack fades at the edges of its picture and reads the pixels around each one. A part has a picture of its
        // own, so that the pack does not show the windows of the part beside it.
        const bool isPart = !strip.partLogical.isEmpty();
        const RectI areaPx = isPart
            ? logicalToOutputPixelsUnclamped(strip.partLogical, outLogical, effScale).intersected(fullPx)
            : fullPx;
        if (areaPx.isEmpty()) {
            continue;
        }
        const std::uint32_t stripPicture = isPart ? addPartPass(framePlan, stripTargetId, areaPx) : stripTargetId;
        const std::uint32_t belowPicture = isPart ? addPartPass(framePlan, belowTargetId, areaPx) : belowTargetId;
        if (stripPicture == 0 || belowPicture == 0) {
            continue;
        }
        const float offDev = static_cast<float>(strip.offsetLogicalPx * effScale);
        const float velDev = static_cast<float>(strip.velocityLogicalPxPerSec * effScale);
        const float axisExtent =
            static_cast<float>(std::max<std::int32_t>(1, strip.verticalAxis ? areaPx.height : areaPx.width));

        std::array<float, 4> stripRectDev{0.0f, 0.0f, static_cast<float>(areaPx.width),
                                          static_cast<float>(areaPx.height)};
        if (!strip.workAreaLogical.isEmpty()) {
            stripRectDev = {
                static_cast<float>((strip.workAreaLogical.x - outLogical.x) * effScale - areaPx.x),
                static_cast<float>((strip.workAreaLogical.y - outLogical.y) * effScale - areaPx.y),
                static_cast<float>(strip.workAreaLogical.width * effScale),
                static_cast<float>(strip.workAreaLogical.height * effScale),
            };
        }

        CustomShaderDrawData cd;
        cd.programId = pack.programId;
        cd.programGeneration = pack.programGeneration;
        cd.blendMode = CustomShaderBlendMode::OpaqueReplace;
        cd.fboExtent = CustomShaderFboExtent::Anchor;
        cd.time = strip.timeSeconds;
        cd.frame = strip.frameCounter;
        cd.legSeed = strip.legSeed;
        cd.resolution = {static_cast<float>(areaPx.width), static_cast<float>(areaPx.height)};
        cd.stripAxis = strip.verticalAxis ? std::array<float, 2>{0.0f, 1.0f} : std::array<float, 2>{1.0f, 0.0f};
        cd.stripMotion = {offDev, velDev, offDev / axisExtent, velDev / axisExtent};
        cd.stripRect = stripRectDev;
        cd.userTextureOffscreenTargets[1] = stripPicture; // uStrip
        cd.userTextureOffscreenTargets[2] = belowPicture; // uBelow
        cd.needsAudio = pack.effect.useAudio;
        pack.params.applyTo(cd);

        const auto cdIdx = static_cast<std::int32_t>(plan.customShaderDraws.size());
        plan.customShaderDraws.push_back(cd);
        ++m_augmentedDrawCount;

        // strip_transition.glsl already composites pack output over uBelow via stripComposite().
        QuadDrawItem passItem;
        passItem.op = DrawOpKind::FullscreenTransitionPass;
        passItem.dstPixels = areaPx;
        passItem.customShaderIndex = cdIdx;
        passItem.opacity = 1.0f;
        passItem.opaque = true;

        if (!isPart) {
            plan.draws[stripDrawIdx] = passItem;
            return;
        }
        // The pack draws one part, above the picture that has all of them.
        plan.draws.insert(plan.draws.begin() + static_cast<std::ptrdiff_t>(++next), passItem);
    }
}

void AnimationPackController::augmentWindowAndGhostDraws(const Compositor& compositor, OutputFramePlan& plan)
{
    // Each frame of a moving desktop draws and damages all of the output.
    const bool isMovingDesktop = plan.isDesktopPicture || plan.hasFloatingWindows;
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

    const RectI planLogical = outputLogicalBounds(compositor, plan.output, plan);
    // The first frame without a surface-extent draw repaints the whole output. The damage also goes to the ring: the
    // buffer of the last frame with the pack has no damage yet, and it would keep the pixels of the pack.
    const auto repaintAfterSurfaceExtentDraw = [&]() {
        if (isMovingDesktop || !m_outputsWithSurfaceExtentDraw.remove(plan.output.raw)) {
            return;
        }
        expandDamageToFullOutput();
        if (m_compositor) {
            m_compositor->damageGlobalRect(planLogical);
        }
    };

    // A decorated window in a morph without a pack has no draw of its surface in the plan, so the loop below does not
    // see it.
    for (const LayoutCrossfadeState& cf : compositor.activeLayoutCrossfades()) {
        ResolvedPack pack;
        if (m_compositor && cf.drawnByPack && resolveLiveLeg(compositor, cf.view, pack) == LiveLeg::None) {
            m_compositor->setLayoutCrossfadeDrawnByPack(cf.view, false);
        }
    }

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
            // A capture with the decoration is a layer, so the packs that cut the window at its edge keep the margin.
            cd.hasSurfaceLayer = gh->isCompositeTexture;
            cd.needsAudio = pack.effect.useAudio;
            if (!gh->iconRect.isEmpty()) {
                cd.iconRect = {static_cast<float>(gh->iconRect.x), static_cast<float>(gh->iconRect.y),
                               static_cast<float>(gh->iconRect.width), static_cast<float>(gh->iconRect.height)};
            }
            const ExactRect ghostCanvas = gh->canvasExact.isEmpty() ? ExactRect::from(gh->canvasRect) : gh->canvasExact;
            const bool isWholeCanvas =
                cd.hasSurfaceLayer && cd.fboExtent == CustomShaderFboExtent::Anchor && !gh->canvasRect.isEmpty();
            const RectI dstPx = isWholeCanvas
                ? cd.populateWholeCanvas(ghostCanvas, planLogical, plan.pixelWidth, plan.pixelHeight, plan.scale)
                : cd.populateExtentGeometry(gh->frameRect, planLogical, plan.pixelWidth, plan.pixelHeight, plan.scale,
                                            ghostCanvas);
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
        const auto layerIt = std::ranges::find(plan.viewLayers, vid, &ViewLayer::view);
        const ViewLayer* const layer = layerIt != plan.viewLayers.end() ? &*layerIt : nullptr;
        const bool isLayerDraw = layer && item.surface.isValid()
            && (item.op == DrawOpKind::OffscreenTexture || item.op == DrawOpKind::ExternalTexture);
        if (!isLayerDraw && item.op != DrawOpKind::TexturedSurface && item.op != DrawOpKind::WobblySurface) {
            continue;
        }
        const ViewHot* const vh = compositor.views().hot(vid);
        if (!vh || vh->geometry.isEmpty() || (vh->surface.isValid() && item.surface != vh->surface)) {
            continue;
        }
        // The draw holds the whole surface texture, so the quad covers the surface rect and the anchor is the frame.
        // Client shadows make the surface larger than the frame. Subsurfaces outside it make the frame larger.
        const RectI surfaceCanvas = compositor.viewSurfaceTextureRect(vid, vh->geometry);

        ResolvedPack pack;
        const LiveLeg leg = resolveLiveLeg(compositor, vid, pack);
        const LayoutCrossfadeState* const cf = compositor.activeLayoutCrossfadeForView(vid);
        if (cf && m_compositor && leg != LiveLeg::HeldMove && leg != LiveLeg::TabSwitch) {
            m_compositor->setLayoutCrossfadeDrawnByPack(vid, leg == LiveLeg::Morph);
        }
        if (leg == LiveLeg::None) {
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
        cd.windowOpacity = vh->opacity;
        cd.surfaceOpacity = 1.0f;
        cd.surfaceFocused = (compositor.activeView() == vid);
        cd.needsAudio = pack.effect.useAudio;

        RectI anchor = vh->geometry;
        ExactRect canvas = ExactRect::from(surfaceCanvas);
        // Slot 3 of a tab switch and of a morph holds the old picture.
        int packTextures = 3;
        const bool isWholeCanvas = layer && cd.fboExtent == CustomShaderFboExtent::Anchor;
        // The card of the pack is the window with its title bar and its border. A pack that draws only its card cuts at
        // the edge of the card, so the card is then the whole picture.
        const RectI frame = layer ? layer->frameLogical : vh->geometry;
        const ExactRect card = isWholeCanvas ? layer->canvasLogical : ExactRect::from(frame);
        // The decoration is as wide on the right as on the left, and as high at the bottom as the border on the left.
        const double frameSide = vh->geometry.x - frame.x;
        const double frameTop = vh->geometry.y - frame.y;
        const double cardSide = frame.x - card.x;
        const double cardTop = frame.y - card.y;
        const double cardRight = card.x + card.width - frame.right64();
        const double cardBottom = card.y + card.height - frame.bottom64();
        // The old window in its picture, without what its card has outside the frame. The distances go from the frame
        // to the edges of the picture.
        const auto setOldAnchor = [&](double width, double height, double left, double top, double right, double bottom,
                                      bool hasDecoration) {
            // The old picture without a decoration leaves the place for it free.
            const double side = cardSide + (hasDecoration ? 0.0 : frameSide);
            const double above = cardTop + (hasDecoration ? 0.0 : frameTop);
            const double beside = cardRight + (hasDecoration ? 0.0 : frameSide);
            const double below = cardBottom + (hasDecoration ? 0.0 : frameSide);
            cd.setOldAnchorFromCanvas(width + side + beside, height + above + below, left - side, top - above,
                                      right - beside, bottom - below);
        };
        // The card of a late client is its content, and not the whole window. The old picture and the start of the path
        // take the same part.
        const RectI pathEnd = leg == LiveLeg::Morph ? cf->pathEnd() : vh->geometry;
        const double cardShareX = layer ? (frame.width - 2.0 * frameSide) / std::max(1, pathEnd.width) : 1.0;
        const double cardShareY = layer ? (frame.height - frameTop - frameSide) / std::max(1, pathEnd.height) : 1.0;
        switch (leg) {
        case LiveLeg::HeldMove: {
            const HeldMoveState& hm = *compositor.activeHeldMoveForView(vid);
            cd.time = hm.progress;
            cd.frame = hm.frameCounter;
            cd.legSeed = hm.legSeed;
            cd.mouse = {hm.pointerLocalX, hm.pointerLocalY, hm.pointerNormX, hm.pointerNormY};
            if (layer) {
                cd.mouse[0] += static_cast<float>(vh->geometry.x - card.x);
                cd.mouse[1] += static_cast<float>(vh->geometry.y - card.y);
                cd.mouse[2] = std::clamp(cd.mouse[0] / static_cast<float>(std::max(1.0, card.width)), 0.0f, 1.0f);
                cd.mouse[3] = std::clamp(cd.mouse[1] / static_cast<float>(std::max(1.0, card.height)), 0.0f, 1.0f);
            }
            cd.moveTrail = hm.moveTrail;
            cd.moveMesh = hm.moveMesh;
            break;
        }
        case LiveLeg::TabSwitch: {
            const TabSwitchState& ts = *compositor.activeTabSwitchForView(vid);
            cd.isReversed = ts.reversed;
            cd.time = ts.progress;
            cd.frame = ts.frameCounter;
            cd.legSeed = ts.legSeed;
            cd.oldWindowOpacity = ts.oldWindowOpacity;
            cd.hasOldWindow = (ts.oldSnapshotTextureId != 0);
            packTextures = 2;
            if (ts.oldSnapshotTextureId != 0) {
                // old_content.glsl aliases uOldWindow to uTexture3 (slot 3).
                cd.userTextureHandles[3] = ts.oldSnapshotTextureId;
                // The old tab stays where it was on the screen. The two windows can have different sizes and
                // decorations.
                const ExactRect old = ts.oldCanvasFor(vh->geometry);
                cd.setOldAnchorFromCanvas(card.width, card.height, card.x - old.x, card.y - old.y,
                                          old.x + old.width - card.x - card.width,
                                          old.y + old.height - card.y - card.height);
            }
            break;
        }
        case LiveLeg::Morph: {
            cd.time = cf->progress;
            cd.frame = cf->frameCounter;
            cd.legSeed = cf->legSeed;
            cd.oldWindowOpacity = cf->oldWindowOpacity;
            cd.hasOldWindow = (cf->snapshotTextureId != 0);
            cd.fromRect = {static_cast<float>(cf->fromRect.x), static_cast<float>(cf->fromRect.y),
                           static_cast<float>(cf->fromRect.width), static_cast<float>(cf->fromRect.height)};
            // The packs move the window from its place at the end of the path, so the quad is there.
            anchor = pathEnd;
            canvas = compositor.morphTexture(*cf);
            cd.toRect = {static_cast<float>(anchor.x), static_cast<float>(anchor.y), static_cast<float>(anchor.width),
                         static_cast<float>(anchor.height)};
            packTextures = 2;
            if (cf->snapshotTextureId != 0) {
                cd.userTextureHandles[3] = cf->snapshotTextureId;
                // The old frame inside the canvas of its snapshot.
                const double contentW = cf->contentWidth * cf->contentScaleX;
                const double contentH = cf->contentHeight * cf->contentScaleY;
                const double cardW = contentW / cf->shownShareX * cardShareX;
                const double cardH = contentH / cf->shownShareY * cardShareY;
                const double side = cf->decorationSide;
                const double above = cf->decorationTop;
                setOldAnchor(cardW + 2.0 * side, cardH + above + side, cf->canvasLeft + cf->canvasRest[0] - side,
                             cf->canvasTop + cf->canvasRest[1] - above,
                             cf->canvasRight + cf->canvasRest[2] - side + contentW - cardW,
                             cf->canvasBottom + cf->canvasRest[3] - side + contentH - cardH,
                             side != 0.0 || above != 0.0);
            }
            break;
        }
        case LiveLeg::Transform: {
            const Transform2DState& tr = *compositor.activeTransform2DForView(vid);
            cd.isReversed = tr.isReversed;
            cd.time = tr.shaderTime();
            cd.frame = tr.frameCounter;
            cd.legSeed = tr.legSeed;
            if (!tr.iconRect.isEmpty()) {
                cd.iconRect = {static_cast<float>(tr.iconRect.x), static_cast<float>(tr.iconRect.y),
                               static_cast<float>(tr.iconRect.width), static_cast<float>(tr.iconRect.height)};
            }
            break;
        }
        case LiveLeg::None:
            break;
        }

        if (layer) {
            // The layer has the decoration around the window, and the opacity of the window is in it.
            cd.hasSurfaceLayer = true;
            cd.sourceOffscreenTargetId = layer->offscreenTargetId;
            cd.sourceTextureId = layer->externalTextureId;
            cd.windowOpacity = 1.0f;
            // At the end of the path of a morph. The picture already has the size of that place.
            const std::int32_t dx = anchor.x - vh->geometry.x;
            const std::int32_t dy = anchor.y - vh->geometry.y;
            canvas = layer->canvasLogical;
            canvas.x += dx;
            canvas.y += dy;
            anchor = frame.translated(dx, dy);
            if (leg == LiveLeg::Morph) {
                cd.fromRect = {static_cast<float>(cf->fromRect.x - frameSide),
                               static_cast<float>(cf->fromRect.y - frameTop),
                               static_cast<float>(cf->fromRect.width * cardShareX + 2.0 * frameSide),
                               static_cast<float>(cf->fromRect.height * cardShareY + frameTop + frameSide)};
                cd.toRect = {static_cast<float>(anchor.x), static_cast<float>(anchor.y),
                             static_cast<float>(anchor.width), static_cast<float>(anchor.height)};
            }
            // A draw with a surface shows that surface.
            item.surface = {};
            item.buffer = {};
        }
        if (const Transform2DState* const fade = compositor.activeTransform2DForView(vid);
            fade && leg != LiveLeg::Transform) {
            // The window still fades in, and the pack of another animation draws it.
            const float shown = std::clamp(fade->curOpacity, 0.0f, 1.0f);
            cd.windowOpacity *= shown;
            if (leg == LiveLeg::Morph) {
                cd.oldWindowOpacity *= shown;
            }
        }
        bindPackUserTextures(pack.effect, cd, packTextures);
        const RectI outLogical = plan.areaFor(vid, planLogical);
        const RectI dstPx = isWholeCanvas
            ? cd.populateWholeCanvas(canvas, outLogical, plan.pixelWidth, plan.pixelHeight, plan.scale)
            : cd.populateExtentGeometry(anchor, outLogical, plan.pixelWidth, plan.pixelHeight, plan.scale, canvas);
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

    if (hasSurfaceExtentDraw && !isMovingDesktop) {
        expandDamageToFullOutput();
        m_outputsWithSurfaceExtentDraw.insert(plan.output.raw);
        if (m_compositor) {
            m_compositor->damageGlobalRect(planLogical);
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
    if (plan.isDesktopPicture) {
        augmentWindowAndGhostDraws(compositor, plan);
        return;
    }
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
        if (plan.hasFloatingWindows) {
            augmentWindowAndGhostDraws(compositor, plan);
        }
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
