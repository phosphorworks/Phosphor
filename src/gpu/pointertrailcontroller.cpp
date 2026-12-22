// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <gpu/PointerTrailController.h>

#include <core/Compositor.h>
#include <core/Trace.h>
#include <gpu/Renderer.h>
#include <gpu/ShaderParamDecode.h>

#include <PhosphorPointer/PointerShaderContract.h>
#include <PhosphorShaders/BaseUniforms.h>
#include <PhosphorSurface/DecorationSurfaceRegistry.h>

#include <QColor>
#include <QDir>
#include <QFileInfo>
#include <QObject>

#include <algorithm>
#include <cmath>
#include <limits>

namespace Phosphor {

namespace {

constexpr std::uint32_t kEvdevBtnLeft = 272u;
constexpr std::uint32_t kEvdevBtnRight = 273u;
constexpr std::uint32_t kEvdevBtnMiddle = 274u;
constexpr qint64 kEpochMismatchThresholdMs = 60000;

[[nodiscard]] Qt::MouseButton evdevToQtMouseButton(std::uint32_t evdevButton) noexcept
{
    switch (evdevButton) {
    case kEvdevBtnLeft:
        return Qt::LeftButton;
    case kEvdevBtnRight:
        return Qt::RightButton;
    case kEvdevBtnMiddle:
        return Qt::MiddleButton;
    default:
        return Qt::NoButton;
    }
}

[[nodiscard]] QString fallbackPointerVertexSource()
{
    return QStringLiteral(
        "#version 450\n"
        "#include <pointer_uniforms.glsl>\n"
        "layout(location = 0) in vec2 position;\n"
        "layout(location = 1) in vec2 texCoord;\n"
        "layout(location = 0) out vec2 vTexCoord;\n"
        "void main() {\n"
        "    vTexCoord = texCoord;\n"
        "    gl_Position = qt_Matrix * vec4(position, 0.0, 1.0);\n"
        "}\n");
}

[[nodiscard]] std::uint64_t mixPointerKey64(std::uint64_t a, std::uint64_t b) noexcept
{
    std::uint64_t h = a ^ (b + 0x9e3779b97f4a7c15ULL + (a << 6u) + (a >> 2u));
    h = (h ^ (h >> 30u)) * 0xbf58476d1ce4e5b9ULL;
    h = (h ^ (h >> 27u)) * 0x94d049bb133111ebULL;
    return h ^ (h >> 31u);
}

[[nodiscard]] double effectiveOutputScale(const OutputHot& oh) noexcept
{
    return (std::isfinite(oh.fractionalScale) && oh.fractionalScale > 0.01) ? oh.fractionalScale : 1.0;
}

[[nodiscard]] OutputId findOutputContainingPoint(const Compositor& compositor, double globalX, double globalY) noexcept
{
    const auto ix = static_cast<std::int64_t>(std::floor(globalX));
    const auto iy = static_cast<std::int64_t>(std::floor(globalY));
    OutputId closestId;
    double bestDist2 = std::numeric_limits<double>::max();

    for (const OutputId oid : compositor.outputs().ids()) {
        const OutputHot* const oh = compositor.outputs().hot(oid);
        if (!oh || !oh->enabled || !oh->powerOn || oh->logicalGeometry.isEmpty()) {
            continue;
        }
        const RectI& g = oh->logicalGeometry;
        if (ix >= g.x && ix < g.right64() && iy >= g.y && iy < g.bottom64()) {
            return oid;
        }
        const double cx = std::clamp(globalX, static_cast<double>(g.x), static_cast<double>(g.right64() - 1));
        const double cy = std::clamp(globalY, static_cast<double>(g.y), static_cast<double>(g.bottom64() - 1));
        const double dx = globalX - cx;
        const double dy = globalY - cy;
        const double d2 = dx * dx + dy * dy;
        if (d2 < bestDist2) {
            bestDist2 = d2;
            closestId = oid;
        }
    }
    return closestId;
}

[[nodiscard]] QPointF globalLogicalToOutputDevicePx(const OutputHot& oh, double globalX, double globalY) noexcept
{
    const double scale = effectiveOutputScale(oh);
    return QPointF((globalX - static_cast<double>(oh.logicalGeometry.x)) * scale,
                   (globalY - static_cast<double>(oh.logicalGeometry.y)) * scale);
}

[[nodiscard]] QRectF clampDeviceRectToOutput(const QRectF& rect, std::int32_t pixelW, std::int32_t pixelH) noexcept
{
    if (!rect.isValid() || rect.isEmpty() || pixelW <= 0 || pixelH <= 0) {
        return {};
    }
    const QRectF bounds(0.0, 0.0, static_cast<double>(pixelW), static_cast<double>(pixelH));
    const QRectF clipped = rect.intersected(bounds);
    return clipped.isEmpty() ? QRectF{} : clipped;
}

[[nodiscard]] PointerTrailDrawData buildPointerTrailDrawData(const PhosphorPointerShaders::PointerFrameState& fs,
                                                             const QRectF& cursorRectPx, bool hasSprite,
                                                             double reachLogicalPx) noexcept
{
    PointerTrailDrawData pt;
    const float scaleF = static_cast<float>(fs.scale > 0.0 ? fs.scale : 1.0);
    const float reachLogicalF = static_cast<float>(std::max(0.0, reachLogicalPx));

    pt.velocity = {
        fs.velocity.x(),
        fs.velocity.y(),
        fs.velocity.length(),
        static_cast<float>(fs.filteredSpeed),
    };
    pt.press = {
        static_cast<float>(fs.pressPos.x()),
        static_cast<float>(fs.pressPos.y()),
        static_cast<float>(fs.pressSecondsSince),
        static_cast<float>(fs.pressButton),
    };
    pt.release = {
        static_cast<float>(fs.releasePos.x()),
        static_cast<float>(fs.releasePos.y()),
        static_cast<float>(fs.releaseSecondsSince),
        static_cast<float>(fs.releaseButton),
    };
    const int clampedCount =
        std::clamp(fs.trailCount, 0, PhosphorPointerShaders::PointerShaderContract::kMaxTrailPoints);
    pt.state = {
        static_cast<float>(fs.buttons),
        static_cast<float>(fs.idleSeconds),
        scaleF,
        static_cast<float>(clampedCount),
    };
    pt.cursorRect = {
        static_cast<float>(cursorRectPx.x()),
        static_cast<float>(cursorRectPx.y()),
        static_cast<float>(cursorRectPx.width()),
        static_cast<float>(cursorRectPx.height()),
    };
    pt.flags = {
        hasSprite ? 1.0f : 0.0f,
        reachLogicalF * scaleF,
        PhosphorShaders::clampLegSeed(fs.pressSeed),
        PhosphorShaders::clampLegSeed(fs.releaseSeed),
    };
    for (int i = 0; i < clampedCount; ++i) {
        const QVector4D& sample = fs.trail[static_cast<std::size_t>(i)];
        pt.trail[static_cast<std::size_t>(i)] = {sample.x(), sample.y(), sample.z(), sample.w()};
    }
    pt.hasSprite = hasSprite;
    pt.reachLogicalPx = reachLogicalF;
    return pt;
}

} // namespace

PointerTrailController::PointerTrailController()
{
    m_effectsChangedConn =
        QObject::connect(&m_registry, &PhosphorPointerShaders::PointerShaderRegistry::effectsChanged, [this]() {
            onRegistryEffectsChanged();
        });
    m_presetsChangedConn =
        QObject::connect(&m_presetRegistry, &PhosphorShaders::ShaderPresetRegistry::presetsChanged, [this]() {
            invalidateChainCache();
            damageAllLiveOutputs();
        });
}

PointerTrailController::~PointerTrailController()
{
    detach();
    QObject::disconnect(m_effectsChangedConn);
    QObject::disconnect(m_presetsChangedConn);
}

void PointerTrailController::attach(Compositor& compositor, Renderer& renderer)
{
    detach();
    m_compositor = &compositor;
    m_renderer = &renderer;
    invalidateChainCache();

    PointerObserver obs;
    obs.userData = this;
    obs.onPointerMotion = &PointerTrailController::handlePointerMotion;
    obs.onPointerWarp = &PointerTrailController::handlePointerWarp;
    obs.onPointerButton = &PointerTrailController::handlePointerButton;
    obs.onOutputRemoved = &PointerTrailController::handleOutputRemoved;
    m_compositor->setPointerObserver(obs);

    m_renderer->setPointerPreFrameCallback(&PointerTrailController::handlePreFrame, this);
    m_renderer->setPointerAugmentCallback(&PointerTrailController::handlePlanAugment, this);
    m_renderer->setPointerDeviceResetCallbacks(&PointerTrailController::handleBeforeDeviceReset,
                                               &PointerTrailController::handleAfterDeviceReset, this);

    m_pressedButtons = Qt::NoButton;
    for (const std::uint32_t btn : m_compositor->input().pressedButtons()) {
        const Qt::MouseButton qtBtn = evdevToQtMouseButton(btn);
        if (qtBtn != Qt::NoButton) {
            m_pressedButtons |= qtBtn;
        }
    }
}

void PointerTrailController::detach()
{
    if (m_compositor) {
        damageAllLiveOutputs();
        m_compositor->setPointerObserver(PointerObserver{});
        m_compositor->clearPointerForceSoftwareCursor();
        m_compositor->clearPointerTrailActive();
        m_compositor->setPointerNeedsCursorSprite(false);
    }
    if (m_renderer) {
        for (auto& [oid, st] : m_outputStates) {
            releaseOutputMultipass(st);
        }
        m_renderer->setPointerPreFrameCallback(nullptr, nullptr);
        m_renderer->setPointerAugmentCallback(nullptr, nullptr);
        m_renderer->setPointerDeviceResetCallbacks(nullptr, nullptr, nullptr);
    }
    m_outputStates.clear();
    m_packProgramIds.clear();
    invalidateChainCache();
    m_pressedButtons = Qt::NoButton;
    m_lastPointerOutput = OutputId{};
    m_hasFrameClock = false;
    m_lastRawFrameMs = 0;
    m_frameTimeMs = 0;
    m_lastFrameMonotonicNs = 0;
    m_hasInputClock = false;
    m_lastRawInputMs = 0;
    m_rawInputUnwrappedMs = 0;
    m_inputToFrameOffsetMs = 0;
    m_hasInputEpochOffset = false;
    m_preFrameSerial = 0;
    m_compositor = nullptr;
    m_renderer = nullptr;
}

void PointerTrailController::addPackSearchPath(const QString& path, PhosphorFsLoader::LiveReload liveReload)
{
    m_registry.addSearchPath(path, liveReload);
    PhosphorShaders::seedPackPresets(m_presetRegistry, PhosphorShaders::ShaderFamily::Pointer,
                                     m_registry.availableEffects());
    invalidateChainCache();
}

void PointerTrailController::addPackSearchPaths(const QStringList& paths, PhosphorFsLoader::LiveReload liveReload)
{
    m_registry.addSearchPaths(paths, liveReload);
    PhosphorShaders::seedPackPresets(m_presetRegistry, PhosphorShaders::ShaderFamily::Pointer,
                                     m_registry.availableEffects());
    invalidateChainCache();
}

QStringList PointerTrailController::availablePackIds() const
{
    const QList<PhosphorPointerShaders::PointerShaderEffect> effects = m_registry.availableEffects();
    QStringList ids;
    ids.reserve(effects.size());
    for (const auto& eff : effects) {
        if (!eff.id.isEmpty()) {
            ids.append(eff.id);
        }
    }
    ids.sort();
    return ids;
}

void PointerTrailController::setDecorationTree(const PhosphorSurfaceShaders::DecorationProfileTree& tree)
{
    if (m_decorationTree == tree) {
        return;
    }
    m_decorationTree = tree;
    invalidateChainCache();
    for (auto& [oid, st] : m_outputStates) {
        releaseOutputMultipass(st);
    }
    damageAllLiveOutputs();
}

void PointerTrailController::setPointerChain(const PhosphorSurfaceShaders::DecorationProfile& profile)
{
    PhosphorSurfaceShaders::DecorationProfileTree next = m_decorationTree;
    next.setOverride(PhosphorSurfaceShaders::decorationPointerPath(), profile);
    setDecorationTree(next);
}

void PointerTrailController::setPerformancePolicy(const PerformancePolicy& policy)
{
    if (m_policy == policy) {
        return;
    }
    m_policy = policy;
    invalidateChainCache();
    if (!m_policy.enabled) {
        for (auto& [oid, st] : m_outputStates) {
            releaseOutputMultipass(st);
        }
    }
    damageAllLiveOutputs();
}

void PointerTrailController::invalidateChainCache() noexcept
{
    m_chainDirty = true;
    m_cachedTextureHandles.clear();
}

void PointerTrailController::damageAllLiveOutputs()
{
    if (!m_compositor) {
        return;
    }
    for (const auto& [oid, st] : m_outputStates) {
        if (!st.lastDamagePx.isEmpty()) {
            damageOutputDeviceRect(oid, st.lastDamagePx);
        } else if (st.suppressed || st.wasLive) {
            if (const OutputHot* const oh = m_compositor->outputs().hot(oid)) {
                m_compositor->damageGlobalRect(oh->logicalGeometry);
            }
        }
    }
}

ShaderProgramSpec
PointerTrailController::buildProgramSpec(const PhosphorPointerShaders::PointerShaderEffect& effect) const
{
    ShaderProgramSpec spec;
    spec.packId = QStringLiteral("pointer:") + effect.id;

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
        const QStringList canonicalIncludes =
            PhosphorPointerShaders::PointerShaderRegistry::includePathsFor(effect.sourceDir, QString{});
        for (const QString& inc : canonicalIncludes) {
            addIncludeDir(inc);
        }
    }
    for (const QString& searchRoot : m_registry.searchPaths()) {
        addIncludeDir(QDir(searchRoot).filePath(QStringLiteral("shared")));
        addIncludeDir(searchRoot);
    }

    spec.currentFileDir = effect.sourceDir;
    spec.includePaths = includes;

    if (!effect.vertexShaderPath.isEmpty() && QFileInfo::exists(effect.vertexShaderPath)) {
        spec.vertexShaderPath = effect.vertexShaderPath;
    } else {
        QString sharedVert;
        for (const QString& inc : includes) {
            const QString candidate = QDir(inc).filePath(QStringLiteral("pointer.vert"));
            if (QFileInfo::exists(candidate)) {
                sharedVert = candidate;
                break;
            }
        }
        if (!sharedVert.isEmpty()) {
            spec.vertexShaderPath = sharedVert;
        } else {
            spec.vertexSource = fallbackPointerVertexSource();
        }
    }

    spec.fragmentShaderPath = effect.fragmentShaderPath;
    spec.paramPreamble = PhosphorPointerShaders::PointerShaderRegistry::paramPreamble(effect);
    spec.entryPrologue = PhosphorPointerShaders::PointerShaderRegistry::pointerEntryPrologue();
    spec.entryCandidates = PhosphorPointerShaders::PointerShaderRegistry::pointerEntryCandidates();

    if (effect.isMultipass) {
        const int maxPasses = std::min<int>(static_cast<int>(effect.bufferShaderPaths.size()),
                                            PhosphorPointerShaders::PointerShaderContract::kMaxBufferPasses);
        for (int i = 0; i < maxPasses; ++i) {
            spec.bufferShaderPaths.append(effect.bufferShaderPaths[i]);
        }
    }

    return spec;
}

std::uint64_t PointerTrailController::ensurePackBaked(const QString& packId)
{
    if (!m_renderer || packId.isEmpty()) {
        return 0;
    }
    if (const auto it = m_packProgramIds.constFind(packId); it != m_packProgramIds.constEnd() && it.value() != 0) {
        return it.value();
    }
    if (!m_registry.hasEffect(packId)) {
        return 0;
    }
    const PhosphorPointerShaders::PointerShaderEffect eff = m_registry.effect(packId);
    if (!eff.isValid()) {
        return 0;
    }
    const std::uint64_t progId = m_renderer->shaderBaker().requestCompile(buildProgramSpec(eff));
    if (progId != 0) {
        m_packProgramIds.insert(packId, progId);
        invalidateChainCache();
    }
    return progId;
}

std::uint64_t PointerTrailController::requestBakePack(const QString& packId)
{
    return ensurePackBaked(packId);
}

int PointerTrailController::requestBakeAllPacks()
{
    if (!m_renderer) {
        return 0;
    }
    int count = 0;
    for (const QString& id : availablePackIds()) {
        if (ensurePackBaked(id) != 0) {
            ++count;
        }
    }
    return count;
}

void PointerTrailController::resetAllHistories()
{
    for (auto& [oid, st] : m_outputStates) {
        st.history.reset();
        releaseOutputMultipass(st);
        if (st.wasLive && !st.lastDamagePx.isEmpty()) {
            damageOutputDeviceRect(oid, st.lastDamagePx);
        }
        st.lastDamagePx = QRectF{};
        st.burstStartMs = -1;
        st.lastFrameMs = -1;
        st.frameCounter = 0;
        st.cachedPreFrameSerial = 0;
        st.wasLive = false;
        st.suppressed = false;
        if (m_compositor) {
            m_compositor->setPointerForceSoftwareCursor(oid, false);
            m_compositor->setPointerTrailActive(oid, false);
        }
    }
    if (m_compositor) {
        m_compositor->setPointerNeedsCursorSprite(false);
    }
}

void PointerTrailController::bindPackUserTextures(const ResolvedStage& stage, CustomShaderDrawData& outData)
{
    if (!m_renderer || stage.effect.textures.isEmpty()) {
        return;
    }
    // Binding 11 (slot 0) holds uCursorSprite. User textures occupy bindings 12..14 (slots 1..3).
    for (std::size_t i = 0; i < stage.textures.size(); ++i) {
        const PackTextureRef& ref = stage.textures[i];
        if (ref.path.isEmpty()) {
            continue;
        }
        // A frame of a live trail takes the handle from the cache. Only a file that is not loaded yet
        // (it can appear later) costs a look at the disk.
        UserTextureCache& cache = m_renderer->userTextureCache();
        std::uint64_t handle = cachedPackTexture(cache, m_cachedTextureHandles, ref.cacheKey);
        if (handle == 0 && QFileInfo::exists(ref.path)) {
            handle = acquirePackTexture(cache, m_cachedTextureHandles, ref.cacheKey, ref.path, ref.wrap);
        }
        if (handle != 0) {
            outData.userTextureHandles[i + 1] = handle;
            outData.userTextureIsCached[i + 1] = true;
        }
    }
}

const PointerTrailController::ResolvedChain& PointerTrailController::ensureResolvedChain()
{
    if (!m_chainDirty && !m_cachedChain.hasPendingBakes) {
        return m_cachedChain;
    }

    if (!m_chainDirty && m_cachedChain.hasPendingBakes && m_renderer) {
        // Re-check only pending shader programs without re-resolving DecorationProfileTree.
        bool anyPending = false;
        double maxTrailSeconds = 0.0;
        double maxTrailWindow = 0.0;
        double maxReachLogicalPx = 0.0;
        bool anyAboveLayer = false;
        bool anyNeedsCursor = false;
        bool anyReady = false;

        for (ResolvedStage& stage : m_cachedChain.stages) {
            if (!stage.ready && stage.programId != 0) {
                if (const auto progOpt = m_renderer->shaderBaker().lookup(stage.programId)) {
                    if (progOpt->state == ShaderBakeState::Ready) {
                        stage.programGeneration = progOpt->generation;
                        stage.ready = true;
                    } else if (progOpt->state == ShaderBakeState::Pending) {
                        anyPending = true;
                    }
                }
            }
            if (stage.ready) {
                maxTrailSeconds = std::max(maxTrailSeconds, std::max(0.0, stage.effect.trailSeconds));
                maxTrailWindow = std::max(maxTrailWindow, stage.effect.resolvedTrailWindow(stage.friendlyParams));
                maxReachLogicalPx = std::max(maxReachLogicalPx, stage.reachLogicalPx);
                anyAboveLayer =
                    anyAboveLayer || (stage.effect.layer == PhosphorPointerShaders::PointerShaderEffect::Layer::Above);
                anyNeedsCursor = anyNeedsCursor || stage.effect.needsCursor;
                anyReady = true;
            }
        }
        m_cachedChain.maxTrailSeconds = maxTrailSeconds;
        m_cachedChain.samplingWindowSeconds = maxTrailWindow > 0.0 ? maxTrailWindow : maxTrailSeconds;
        m_cachedChain.maxReachLogicalPx = maxReachLogicalPx;
        m_cachedChain.anyAboveLayer = anyAboveLayer;
        m_cachedChain.anyNeedsCursor = anyNeedsCursor;
        m_cachedChain.anyReady = anyReady;
        m_cachedChain.hasPendingBakes = anyPending;
        return m_cachedChain;
    }

    ResolvedChain chain;
    m_chainDirty = false;
    if (!m_renderer || !m_policy.enabled) {
        m_cachedChain = std::move(chain);
        return m_cachedChain;
    }

    const PhosphorSurfaceShaders::DecorationProfile rawProfile =
        m_decorationTree.resolve(PhosphorSurfaceShaders::decorationPointerPath());
    const PhosphorSurfaceShaders::DecorationProfile flatProfile = PhosphorSurfaceShaders::withPresetsResolved(
        rawProfile, m_presetRegistry, PhosphorShaders::ShaderFamily::Pointer);

    const QStringList enabledIds = flatProfile.enabledChain();
    if (enabledIds.isEmpty()) {
        m_cachedChain = std::move(chain);
        return m_cachedChain;
    }
    const QVariantMap allPackParams = flatProfile.effectiveParameters();
    double maxTrailWindow = 0.0;

    for (const QString& packId : enabledIds) {
        if (!m_registry.hasEffect(packId)) {
            continue;
        }
        const PhosphorPointerShaders::PointerShaderEffect eff = m_registry.effect(packId);
        if (!eff.isValid()) {
            continue;
        }
        const QVariantMap friendly = allPackParams.value(packId).toMap();
        const std::uint64_t progId = ensurePackBaked(packId);
        // ensurePackBaked may mark m_chainDirty when inserting a new program id. Clear it for this build.
        m_chainDirty = false;

        ResolvedStage stage;
        stage.effect = eff;
        stage.friendlyParams = friendly;
        {
            const QVariantMap translated =
                PhosphorPointerShaders::PointerShaderRegistry::translatePointerParams(stage.effect, friendly);
            stage.params = decodeShaderParamBlock(translated);
            if (!stage.effect.textures.isEmpty()) {
                for (std::size_t i = 0; i < stage.textures.size(); ++i) {
                    const QString texKey = QStringLiteral("uTexture%1").arg(i + 1);
                    stage.textures[i].set(translated.value(texKey).toString(),
                                          translated.value(texKey + QStringLiteral("_wrap")).toString());
                }
            }
        }
        stage.reachLogicalPx = eff.resolvedReach(friendly);
        stage.programId = progId;
        if (progId != 0) {
            if (const auto progOpt = m_renderer->shaderBaker().lookup(progId)) {
                if (progOpt->state == ShaderBakeState::Ready) {
                    stage.programGeneration = progOpt->generation;
                    stage.ready = true;
                } else if (progOpt->state == ShaderBakeState::Pending) {
                    chain.hasPendingBakes = true;
                }
            }
        }

        if (stage.ready) {
            chain.maxTrailSeconds = std::max(chain.maxTrailSeconds, std::max(0.0, eff.trailSeconds));
            maxTrailWindow = std::max(maxTrailWindow, eff.resolvedTrailWindow(friendly));
            chain.maxReachLogicalPx = std::max(chain.maxReachLogicalPx, stage.reachLogicalPx);
            chain.anyAboveLayer =
                chain.anyAboveLayer || (eff.layer == PhosphorPointerShaders::PointerShaderEffect::Layer::Above);
            chain.anyNeedsCursor = chain.anyNeedsCursor || eff.needsCursor;
            chain.anyReady = true;
        }
        chain.stages.push_back(std::move(stage));
    }

    chain.samplingWindowSeconds = maxTrailWindow > 0.0 ? maxTrailWindow : chain.maxTrailSeconds;
    m_cachedChain = std::move(chain);
    return m_cachedChain;
}

qint64 PointerTrailController::unwrapFrameTimeMs(std::uint32_t timestampMs) noexcept
{
    if (timestampMs == 0 && m_hasFrameClock) {
        // Keep the active monotonic clock when capture helpers pass timestampMs = 0.
        return m_frameTimeMs;
    }
    const std::uint64_t monoNowNs = m_compositor ? m_compositor->currentMonotonicNs() : 0;
    if (!m_hasFrameClock) {
        m_hasFrameClock = true;
        m_lastRawFrameMs = timestampMs;
        m_frameTimeMs = static_cast<qint64>(timestampMs);
        m_lastFrameMonotonicNs = monoNowNs;
        if (m_hasInputClock && !m_hasInputEpochOffset
            && std::abs(m_rawInputUnwrappedMs - m_frameTimeMs) > kEpochMismatchThresholdMs) {
            m_inputToFrameOffsetMs = m_frameTimeMs - m_rawInputUnwrappedMs;
            m_hasInputEpochOffset = true;
        }
        return m_frameTimeMs;
    }
    const auto delta = static_cast<std::int32_t>(timestampMs - m_lastRawFrameMs);
    if (delta >= 0) {
        m_frameTimeMs += static_cast<qint64>(delta);
        m_lastRawFrameMs = timestampMs;
        m_lastFrameMonotonicNs = monoNowNs;
        return m_frameTimeMs;
    }
    if (delta > -kEpochMismatchThresholdMs) {
        return m_frameTimeMs;
    }
    m_frameTimeMs += static_cast<qint64>(delta);
    m_lastRawFrameMs = timestampMs;
    m_lastFrameMonotonicNs = monoNowNs;
    return m_frameTimeMs;
}

qint64 PointerTrailController::resolveInputTimeMs(std::uint32_t rawTimeMs) noexcept
{
    if (rawTimeMs == 0) {
        // Nested wl_pointer.enter passes 0. Reuse the active frame or input clock.
        if (m_hasFrameClock) {
            qint64 predictedFrameMs = m_frameTimeMs;
            if (m_compositor && m_lastFrameMonotonicNs != 0) {
                const std::uint64_t monoNowNs = m_compositor->currentMonotonicNs();
                if (monoNowNs >= m_lastFrameMonotonicNs) {
                    predictedFrameMs += static_cast<qint64>((monoNowNs - m_lastFrameMonotonicNs) / 1000000ULL);
                }
            }
            return predictedFrameMs;
        }
        return m_hasInputClock ? (m_rawInputUnwrappedMs + m_inputToFrameOffsetMs) : 0;
    }

    qint64 unwrapped = 0;
    if (!m_hasInputClock) {
        m_hasInputClock = true;
        m_lastRawInputMs = rawTimeMs;
        m_rawInputUnwrappedMs = static_cast<qint64>(rawTimeMs);
        unwrapped = m_rawInputUnwrappedMs;
    } else {
        const auto delta = static_cast<std::int32_t>(rawTimeMs - m_lastRawInputMs);
        if (delta >= 0) {
            m_rawInputUnwrappedMs += static_cast<qint64>(delta);
            m_lastRawInputMs = rawTimeMs;
            unwrapped = m_rawInputUnwrappedMs;
        } else if (delta > -kEpochMismatchThresholdMs) {
            // Preserve the monotonic input head when an evdev timestamp arrives slightly behind.
            unwrapped = m_rawInputUnwrappedMs + static_cast<qint64>(delta);
        } else {
            m_rawInputUnwrappedMs += static_cast<qint64>(delta);
            m_lastRawInputMs = rawTimeMs;
            m_hasInputEpochOffset = false;
            m_inputToFrameOffsetMs = 0;
            unwrapped = m_rawInputUnwrappedMs;
        }
    }

    if (m_hasFrameClock) {
        qint64 predictedFrameMs = m_frameTimeMs;
        if (m_compositor && m_lastFrameMonotonicNs != 0) {
            const std::uint64_t monoNowNs = m_compositor->currentMonotonicNs();
            if (monoNowNs >= m_lastFrameMonotonicNs) {
                predictedFrameMs += static_cast<qint64>((monoNowNs - m_lastFrameMonotonicNs) / 1000000ULL);
            }
        }
        const qint64 aligned = unwrapped + m_inputToFrameOffsetMs;
        if (std::abs(aligned - predictedFrameMs) > kEpochMismatchThresholdMs) {
            // Calibrate a host Wayland pointer epoch onto the compositor frame clock.
            m_inputToFrameOffsetMs = predictedFrameMs - unwrapped;
            m_hasInputEpochOffset = true;
        }
    }
    return unwrapped + m_inputToFrameOffsetMs;
}

void PointerTrailController::damageOutputDeviceRect(OutputId outputId, const QRectF& deviceRectPx)
{
    if (!m_compositor || !outputId.isValid() || deviceRectPx.isEmpty()) {
        return;
    }
    const OutputHot* const oh = m_compositor->outputs().hot(outputId);
    if (!oh || !oh->enabled || !oh->powerOn || oh->pixelWidth <= 0 || oh->pixelHeight <= 0) {
        return;
    }
    const QRectF clipped = clampDeviceRectToOutput(deviceRectPx, oh->pixelWidth, oh->pixelHeight);
    if (clipped.isEmpty()) {
        return;
    }
    const double invScale = 1.0 / effectiveOutputScale(*oh);
    const auto lx0 = oh->logicalGeometry.x + static_cast<std::int64_t>(std::floor(clipped.left() * invScale));
    const auto ly0 = oh->logicalGeometry.y + static_cast<std::int64_t>(std::floor(clipped.top() * invScale));
    const auto lx1 = oh->logicalGeometry.x + static_cast<std::int64_t>(std::ceil(clipped.right() * invScale));
    const auto ly1 = oh->logicalGeometry.y + static_cast<std::int64_t>(std::ceil(clipped.bottom() * invScale));
    const RectI globalLogical = RectI::fromEdges(lx0, ly0, lx1, ly1).intersected(oh->logicalGeometry);
    if (!globalLogical.isEmpty()) {
        m_compositor->damageGlobalRect(globalLogical);
    }
}

void PointerTrailController::releaseOutputMultipass(OutputPointerState& state)
{
    if (m_renderer) {
        for (const std::uint64_t key : state.activeMultipassKeys) {
            m_renderer->customShaders().releaseInstance(key);
        }
    }
    state.activeMultipassKeys.clear();
}

void PointerTrailController::onPointerMotion(std::uint32_t timeMs, double globalX, double globalY)
{
    if (!m_compositor) {
        return;
    }
    const qint64 nowMs = resolveInputTimeMs(timeMs);
    if (!m_compositor->softwareCursor().visible) {
        return;
    }
    const ResolvedChain& chain = ensureResolvedChain();
    if (chain.stages.empty() || !chain.anyReady) {
        return;
    }
    const OutputId oid = findOutputContainingPoint(*m_compositor, globalX, globalY);
    if (!oid.isValid()) {
        return;
    }
    const OutputHot* const oh = m_compositor->outputs().hot(oid);
    if (!oh || !oh->enabled || !oh->powerOn) {
        return;
    }
    const QPointF devPx = globalLogicalToOutputDevicePx(*oh, globalX, globalY);
    OutputPointerState& state = m_outputStates[oid];
    if (m_lastPointerOutput.isValid() && m_lastPointerOutput != oid) {
        // Start a clean stroke on the newly entered output so trails do not bridge across exits.
        // The departed output keeps its own history and decays naturally.
        state.history.reset();
        if (m_pressedButtons != Qt::NoButton) {
            state.history.noteButtons(m_pressedButtons, m_pressedButtons, devPx, nowMs);
        }
        state.burstStartMs = nowMs;
    }
    m_lastPointerOutput = oid;
    if (std::abs(state.configuredSamplingWindow - chain.samplingWindowSeconds) > 1e-6) {
        state.history.setTrailSeconds(chain.samplingWindowSeconds);
        state.configuredSamplingWindow = chain.samplingWindowSeconds;
    }
    state.history.notePointer(devPx, nowMs);
    if (state.burstStartMs < 0) {
        state.burstStartMs = nowMs;
    }

    const bool suppressed = m_compositor->isReducedMotion()
        || (m_policy.suppressWhileFullscreen && m_compositor->outputHasFullscreenView(oid));
    if (!suppressed) {
        const double reachDevicePx = chain.maxReachLogicalPx * effectiveOutputScale(*oh);
        const QRectF dmg = state.history.damageRect(reachDevicePx, nowMs, chain.maxTrailSeconds);
        if (!dmg.isEmpty()) {
            damageOutputDeviceRect(oid, dmg);
        }
    }
}

void PointerTrailController::onPointerWarp(double globalX, double globalY)
{
    if (!m_compositor) {
        return;
    }
    auto resetOutputStroke = [this](OutputId targetOid) {
        const auto it = m_outputStates.find(targetOid);
        if (it == m_outputStates.end()) {
            return;
        }
        OutputPointerState& state = it->second;
        if (state.wasLive && !state.lastDamagePx.isEmpty()) {
            damageOutputDeviceRect(targetOid, state.lastDamagePx);
        }
        state.history.reset();
        releaseOutputMultipass(state);
        state.lastDamagePx = QRectF{};
        state.burstStartMs = -1;
        state.wasLive = false;
        m_compositor->setPointerForceSoftwareCursor(targetOid, false);
        m_compositor->setPointerTrailActive(targetOid, false);
    };

    const OutputId oid = findOutputContainingPoint(*m_compositor, globalX, globalY);
    if (m_lastPointerOutput.isValid() && m_lastPointerOutput != oid) {
        resetOutputStroke(m_lastPointerOutput);
    }
    if (oid.isValid()) {
        resetOutputStroke(oid);
        m_lastPointerOutput = oid;
    } else {
        m_lastPointerOutput = OutputId{};
    }

    bool anyLive = false;
    for (const auto& [outId, st] : m_outputStates) {
        (void)outId;
        if (st.wasLive) {
            anyLive = true;
            break;
        }
    }
    if (!anyLive) {
        m_compositor->setPointerNeedsCursorSprite(false);
    }
}

void PointerTrailController::onPointerButton(std::uint32_t timeMs, std::uint32_t button, bool pressed, double globalX,
                                             double globalY)
{
    const Qt::MouseButton qtBtn = evdevToQtMouseButton(button);
    if (qtBtn == Qt::NoButton) {
        return;
    }
    const Qt::MouseButtons prevButtons = m_pressedButtons;
    if (pressed) {
        m_pressedButtons |= qtBtn;
    } else {
        m_pressedButtons &= ~qtBtn;
    }
    if (!m_compositor) {
        return;
    }
    const qint64 nowMs = resolveInputTimeMs(timeMs);
    if (!m_compositor->softwareCursor().visible) {
        return;
    }
    const ResolvedChain& chain = ensureResolvedChain();
    if (chain.stages.empty() || !chain.anyReady) {
        return;
    }
    const OutputId oid = findOutputContainingPoint(*m_compositor, globalX, globalY);
    if (!oid.isValid()) {
        return;
    }
    const OutputHot* const oh = m_compositor->outputs().hot(oid);
    if (!oh || !oh->enabled || !oh->powerOn) {
        return;
    }
    const QPointF devPx = globalLogicalToOutputDevicePx(*oh, globalX, globalY);
    OutputPointerState& state = m_outputStates[oid];
    if (m_lastPointerOutput.isValid() && m_lastPointerOutput != oid) {
        state.history.reset();
        state.burstStartMs = nowMs;
    }
    m_lastPointerOutput = oid;
    if (std::abs(state.configuredSamplingWindow - chain.samplingWindowSeconds) > 1e-6) {
        state.history.setTrailSeconds(chain.samplingWindowSeconds);
        state.configuredSamplingWindow = chain.samplingWindowSeconds;
    }
    state.history.seedPosition(devPx, nowMs);
    state.history.noteButtons(m_pressedButtons, prevButtons, devPx, nowMs);
    if (state.burstStartMs < 0) {
        state.burstStartMs = nowMs;
    }

    const bool suppressed = m_compositor->isReducedMotion()
        || (m_policy.suppressWhileFullscreen && m_compositor->outputHasFullscreenView(oid));
    if (!suppressed) {
        const double reachDevicePx = chain.maxReachLogicalPx * effectiveOutputScale(*oh);
        const QRectF dmg = state.history.damageRect(reachDevicePx, nowMs, chain.maxTrailSeconds);
        if (!dmg.isEmpty()) {
            damageOutputDeviceRect(oid, dmg);
        }
    }
}

void PointerTrailController::onOutputRemoved(OutputId outputId)
{
    if (m_lastPointerOutput == outputId) {
        m_lastPointerOutput = OutputId{};
    }
    const auto it = m_outputStates.find(outputId);
    if (it != m_outputStates.end()) {
        releaseOutputMultipass(it->second);
        m_outputStates.erase(it);
    }
    if (m_compositor) {
        m_compositor->setPointerForceSoftwareCursor(outputId, false);
        m_compositor->setPointerTrailActive(outputId, false);
    }
}

void PointerTrailController::onPreFrame(std::uint32_t timestampMs)
{
    PHOSPHOR_ZONE_SCOPED_N("PointerTrailController::onPreFrame");
    if (!m_compositor || !m_renderer) {
        return;
    }
    ++m_preFrameSerial;
    const qint64 nowMs = unwrapFrameTimeMs(timestampMs);

    const ResolvedChain& chain = ensureResolvedChain();
    const bool reducedMotion = m_compositor->isReducedMotion();
    const bool chainUsable = m_policy.enabled && !reducedMotion && !chain.stages.empty() && chain.anyReady;
    const bool cursorHidden = !m_compositor->softwareCursor().visible;

    // Keep client SHM cursor buffers uploaded into Renderer whenever a ready needsCursor pack is configured.
    m_compositor->setPointerNeedsCursorSprite(chainUsable && chain.anyNeedsCursor);

    for (auto it = m_outputStates.begin(); it != m_outputStates.end();) {
        const OutputId oid = it->first;
        const OutputHot* const oh = m_compositor->outputs().hot(oid);
        if (!oh || !oh->enabled || !oh->powerOn) {
            releaseOutputMultipass(it->second);
            m_compositor->setPointerForceSoftwareCursor(oid, false);
            m_compositor->setPointerTrailActive(oid, false);
            it = m_outputStates.erase(it);
            continue;
        }

        OutputPointerState& state = it->second;
        if (chainUsable && std::abs(state.configuredSamplingWindow - chain.samplingWindowSeconds) > 1e-6) {
            state.history.setTrailSeconds(chain.samplingWindowSeconds);
            state.configuredSamplingWindow = chain.samplingWindowSeconds;
        }

        if (cursorHidden) {
            state.history.reset();
        }

        const bool fullscreenSuppressed =
            m_policy.suppressWhileFullscreen && m_compositor->outputHasFullscreenView(oid);
        const bool suppressed = !chainUsable || cursorHidden || fullscreenSuppressed;
        const bool historyLive = chainUsable && state.history.isLive(nowMs, chain.maxTrailSeconds);
        const bool live = !suppressed && historyLive;
        state.suppressed = fullscreenSuppressed && chainUsable && historyLive;

        if (live) {
            if (state.burstStartMs < 0) {
                state.burstStartMs = nowMs;
            }
            const double reachDevicePx = chain.maxReachLogicalPx * effectiveOutputScale(*oh);
            const QRectF currDmg = clampDeviceRectToOutput(
                state.history.damageRect(reachDevicePx, nowMs, chain.maxTrailSeconds), oh->pixelWidth, oh->pixelHeight);
            const QRectF combined = state.lastDamagePx.isEmpty() ? currDmg
                : currDmg.isEmpty()                              ? state.lastDamagePx
                                                                 : state.lastDamagePx.united(currDmg);
            if (!combined.isEmpty()) {
                damageOutputDeviceRect(oid, combined);
            }
            state.lastDamagePx = currDmg;
            state.wasLive = true;
            m_compositor->setPointerForceSoftwareCursor(oid, chain.anyAboveLayer);
            m_compositor->setPointerTrailActive(oid, true);
        } else {
            if (state.suppressed) {
                ++m_suppressedFrameCount;
            }
            m_compositor->setPointerTrailActive(oid, false);
            if (state.wasLive) {
                if (!state.lastDamagePx.isEmpty()) {
                    damageOutputDeviceRect(oid, state.lastDamagePx);
                }
                state.lastDamagePx = QRectF{};
                state.wasLive = false;
                state.burstStartMs = -1;
                state.lastFrameMs = -1;
                state.frameCounter = 0;
                state.cachedPreFrameSerial = 0;
                releaseOutputMultipass(state);
                m_compositor->setPointerForceSoftwareCursor(oid, false);
            }
        }
        ++it;
    }
}

void PointerTrailController::augmentOutputPlan(const Compositor& compositor, OutputFramePlan& plan)
{
    PHOSPHOR_ZONE_SCOPED_N("PointerTrailController::augmentOutputPlan");
    if (!m_renderer || !m_policy.enabled || !compositor.softwareCursor().visible || !plan.output.isValid()
        || plan.pixelWidth <= 0 || plan.pixelHeight <= 0) {
        return;
    }
    const auto it = m_outputStates.find(plan.output);
    if (it == m_outputStates.end()) {
        return;
    }
    OutputPointerState& state = it->second;

    const ResolvedChain& chain = ensureResolvedChain();
    if (chain.stages.empty() || !chain.anyReady) {
        return;
    }
    if (compositor.isReducedMotion()
        || (m_policy.suppressWhileFullscreen && compositor.outputHasFullscreenView(plan.output))) {
        return;
    }

    const qint64 nowMs = m_hasFrameClock ? m_frameTimeMs : (m_rawInputUnwrappedMs + m_inputToFrameOffsetMs);
    if (!state.history.isLive(nowMs, chain.maxTrailSeconds)) {
        return;
    }

    const OutputHot* const oh = compositor.outputs().hot(plan.output);
    if (!oh || !oh->enabled || !oh->powerOn) {
        return;
    }

    const double scale = effectiveOutputScale(*oh);
    const PhosphorPointerShaders::PointerFrameState fs = state.history.frameState(nowMs, scale);

    // Resolve cursor sprite rect in output-local device px and optional client cursor surface texture.
    // On an output the pointer has already left, anchor the rect to that output's newest trail sample.
    const SoftwareCursorState& cur = compositor.softwareCursor();
    QRectF cursorRectPx;
    SurfaceId cursorSurface;
    BufferId cursorBuffer;
    std::uint32_t cursorShape = 0;
    bool hasCursorSprite = false;
    if (cur.visible && cur.width > 0 && cur.height > 0) {
        double cx = 0.0;
        double cy = 0.0;
        if (m_lastPointerOutput.isValid() && m_lastPointerOutput != plan.output && fs.trailCount > 0) {
            cx = static_cast<double>(fs.trail[0].x()) - static_cast<double>(cur.hotspotX) * scale;
            cy = static_cast<double>(fs.trail[0].y()) - static_cast<double>(cur.hotspotY) * scale;
        } else {
            cx = static_cast<double>(cur.logicalX - cur.hotspotX - oh->logicalGeometry.x) * scale;
            cy = static_cast<double>(cur.logicalY - cur.hotspotY - oh->logicalGeometry.y) * scale;
        }
        cursorRectPx = QRectF(cx, cy, static_cast<double>(cur.width) * scale, static_cast<double>(cur.height) * scale);
        if (cur.surface.isValid()) {
            if (const SurfaceHot* const csh = compositor.surfaces().hot(cur.surface);
                csh && csh->committed.mapped && !csh->committed.isSinglePixel) {
                cursorSurface = cur.surface;
                cursorBuffer = csh->committed.buffer;
                hasCursorSprite = true;
            }
        } else if (cur.shape != 0) {
            cursorShape = cur.shape;
            hasCursorSprite = true;
        }
    }

    const float resW = static_cast<float>(plan.pixelWidth);
    const float resH = static_cast<float>(plan.pixelHeight);
    QPointF mousePx(0.0, 0.0);
    if (fs.trailCount > 0) {
        mousePx = QPointF(static_cast<double>(fs.trail[0].x()), static_cast<double>(fs.trail[0].y()));
    } else {
        mousePx = globalLogicalToOutputDevicePx(*oh, compositor.input().pointerX(), compositor.input().pointerY());
    }
    const float mouseX = static_cast<float>(mousePx.x());
    const float mouseY = static_cast<float>(mousePx.y());

    if (state.burstStartMs < 0) {
        state.burstStartMs = nowMs;
    }
    const float burstSeconds = static_cast<float>(std::max<qint64>(0, nowMs - state.burstStartMs)) / 1000.0f;

    const bool isLiveFrame = !plan.isOffscreenCapture;
    const bool firstBuildThisFrame =
        isLiveFrame && (m_preFrameSerial == 0 || state.cachedPreFrameSerial != m_preFrameSerial);
    float timeDeltaSeconds = state.cachedTimeDeltaSeconds;
    std::int32_t frameIdx = state.cachedFrameIdx;
    if (firstBuildThisFrame) {
        timeDeltaSeconds = 1.0f / 60.0f;
        if (state.lastFrameMs >= 0 && nowMs > state.lastFrameMs) {
            timeDeltaSeconds =
                std::clamp(static_cast<float>(nowMs - state.lastFrameMs) / 1000.0f, 1.0f / 1000.0f, 0.25f);
        }
        frameIdx = state.frameCounter;
        state.cachedTimeDeltaSeconds = timeDeltaSeconds;
        state.cachedFrameIdx = frameIdx;
    }

    std::vector<QuadDrawItem> belowDraws;
    std::vector<QuadDrawItem> aboveDraws;
    belowDraws.reserve(chain.stages.size());
    aboveDraws.reserve(chain.stages.size());

    for (std::size_t stageIdx = 0; stageIdx < chain.stages.size(); ++stageIdx) {
        const ResolvedStage& stage = chain.stages[stageIdx];
        if (!stage.ready || stage.programId == 0) {
            continue;
        }
        if (plan.isOffscreenCapture && stage.effect.isMultipass && stage.effect.bufferFeedback) {
            // Skip stateful ping-pong feedback passes on offscreen captures so live buffer state stays intact.
            continue;
        }
        const bool stageNeedsSprite = stage.effect.needsCursor && hasCursorSprite;

        const std::int32_t ptIndex = static_cast<std::int32_t>(plan.pointerTrailDraws.size());
        plan.pointerTrailDraws.push_back(
            buildPointerTrailDrawData(fs, cursorRectPx, stageNeedsSprite, stage.reachLogicalPx));

        CustomShaderDrawData drawData;
        drawData.programId = stage.programId;
        drawData.programGeneration = stage.programGeneration;
        drawData.uniformProfile = CustomShaderUniformProfile::Pointer;
        drawData.blendMode = CustomShaderBlendMode::PremultipliedAlpha;
        drawData.fboExtent = CustomShaderFboExtent::Surface;
        drawData.pointerTrailIndex = ptIndex;
        drawData.time = burstSeconds;
        drawData.timeDelta = timeDeltaSeconds;
        drawData.frame = frameIdx;
        drawData.resolution = {resW, resH};
        drawData.mouse = {mouseX, mouseY, mouseX / std::max(1.0f, resW), mouseY / std::max(1.0f, resH)};
        drawData.surfaceScale = static_cast<float>(scale);
        drawData.surfaceOpacity = 1.0f;

        if (stage.effect.isMultipass && !stage.effect.bufferShaderPaths.isEmpty()) {
            const std::uint8_t bufCount = static_cast<std::uint8_t>(
                std::min<int>(static_cast<int>(stage.effect.bufferShaderPaths.size()),
                              PhosphorPointerShaders::PointerShaderContract::kMaxBufferPasses));
            drawData.bufferCount = bufCount;
            drawData.bufferFeedback = stage.effect.bufferFeedback;
            drawData.bufferScale = static_cast<float>(stage.effect.bufferScale);
            drawData.halfFloatBuffers = false;

            const std::uint64_t instKey =
                mixPointerKey64(mixPointerKey64(stage.programId, static_cast<std::uint64_t>(plan.output.raw)),
                                static_cast<std::uint64_t>(stageIdx) + 0x504F494E54455200ULL)
                | (1ULL << 62u);
            drawData.instanceKey = instKey;
            if (std::find(state.activeMultipassKeys.begin(), state.activeMultipassKeys.end(), instKey)
                == state.activeMultipassKeys.end()) {
                state.activeMultipassKeys.push_back(instKey);
            }
        }

        stage.params.applyTo(drawData);
        bindPackUserTextures(stage, drawData);

        const std::int32_t customIdx = static_cast<std::int32_t>(plan.customShaderDraws.size());
        plan.customShaderDraws.push_back(drawData);

        QuadDrawItem item;
        item.op = DrawOpKind::PointerTrailPass;
        item.dstPixels = RectI{0, 0, plan.pixelWidth, plan.pixelHeight};
        item.opacity = 1.0f;
        item.opaque = false;
        item.customShaderIndex = customIdx;
        if (stageNeedsSprite) {
            item.surface = cursorSurface;
            item.buffer = cursorBuffer;
            item.cursorShape = cursorShape;
        }

        if (stage.effect.layer == PhosphorPointerShaders::PointerShaderEffect::Layer::Above) {
            aboveDraws.push_back(item);
        } else {
            belowDraws.push_back(item);
        }
    }

    if (belowDraws.empty() && aboveDraws.empty()) {
        return;
    }

    // Locate the software cursor draw item so Below stages paint under it and Above stages paint over it.
    std::size_t cursorPos = plan.draws.size();
    for (std::size_t i = plan.draws.size(); i > 0; --i) {
        if (plan.draws[i - 1].isSoftwareCursor) {
            cursorPos = i - 1;
            break;
        }
    }

    if (!belowDraws.empty()) {
        plan.draws.insert(plan.draws.begin() + static_cast<std::ptrdiff_t>(cursorPos), belowDraws.begin(),
                          belowDraws.end());
    }
    if (!aboveDraws.empty()) {
        plan.draws.insert(plan.draws.end(), aboveDraws.begin(), aboveDraws.end());
    }

    if (firstBuildThisFrame) {
        state.cachedPreFrameSerial = m_preFrameSerial;
        state.lastFrameMs = nowMs;
        ++state.frameCounter;
        m_augmentedDrawCount += belowDraws.size() + aboveDraws.size();
    }
}

bool PointerTrailController::isLiveOnOutput(OutputId outputId) const noexcept
{
    const auto it = m_outputStates.find(outputId);
    return it != m_outputStates.end() && it->second.wasLive;
}

bool PointerTrailController::isSuppressedOnOutput(OutputId outputId) const noexcept
{
    const auto it = m_outputStates.find(outputId);
    return it != m_outputStates.end() && it->second.suppressed;
}

QRectF PointerTrailController::lastDamagePxOnOutput(OutputId outputId) const noexcept
{
    const auto it = m_outputStates.find(outputId);
    return it != m_outputStates.end() ? it->second.lastDamagePx : QRectF{};
}

void PointerTrailController::onRegistryEffectsChanged()
{
    PhosphorShaders::seedPackPresets(m_presetRegistry, PhosphorShaders::ShaderFamily::Pointer,
                                     m_registry.availableEffects());
    m_packProgramIds.clear();
    invalidateChainCache();
    for (auto& [oid, st] : m_outputStates) {
        releaseOutputMultipass(st);
    }
    damageAllLiveOutputs();
}

void PointerTrailController::onBeforeDeviceReset()
{
    for (auto& [oid, st] : m_outputStates) {
        releaseOutputMultipass(st);
    }
}

void PointerTrailController::onAfterDeviceReset(bool recovered)
{
    if (!recovered) {
        return;
    }
    damageAllLiveOutputs();
}

void PointerTrailController::handlePointerMotion(void* userData, std::uint32_t timeMs, double globalX, double globalY)
{
    if (auto* self = static_cast<PointerTrailController*>(userData)) {
        self->onPointerMotion(timeMs, globalX, globalY);
    }
}

void PointerTrailController::handlePointerWarp(void* userData, double globalX, double globalY)
{
    if (auto* self = static_cast<PointerTrailController*>(userData)) {
        self->onPointerWarp(globalX, globalY);
    }
}

void PointerTrailController::handlePointerButton(void* userData, std::uint32_t timeMs, std::uint32_t button,
                                                 bool pressed, double globalX, double globalY)
{
    if (auto* self = static_cast<PointerTrailController*>(userData)) {
        self->onPointerButton(timeMs, button, pressed, globalX, globalY);
    }
}

void PointerTrailController::handleOutputRemoved(void* userData, OutputId outputId)
{
    if (auto* self = static_cast<PointerTrailController*>(userData)) {
        self->onOutputRemoved(outputId);
    }
}

void PointerTrailController::handlePreFrame(void* userData, std::uint32_t timestampMs)
{
    if (auto* self = static_cast<PointerTrailController*>(userData)) {
        self->onPreFrame(timestampMs);
    }
}

void PointerTrailController::handlePlanAugment(void* userData, const Compositor& compositor, OutputFramePlan& plan)
{
    if (auto* self = static_cast<PointerTrailController*>(userData)) {
        self->augmentOutputPlan(compositor, plan);
    }
}

void PointerTrailController::handleBeforeDeviceReset(void* userData)
{
    if (auto* self = static_cast<PointerTrailController*>(userData)) {
        self->onBeforeDeviceReset();
    }
}

void PointerTrailController::handleAfterDeviceReset(void* userData, bool recovered)
{
    if (auto* self = static_cast<PointerTrailController*>(userData)) {
        self->onAfterDeviceReset(recovered);
    }
}

} // namespace Phosphor
