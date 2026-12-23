// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <gpu/MotionRuntime.h>

#include <core/AccessibilityState.h>
#include <core/Compositor.h>
#include <core/Trace.h>

#include <QJsonDocument>
#include <QJsonObject>

#include <algorithm>
#include <cmath>
#include <utility>

namespace Phosphor {

OutputClock::OutputClock(OutputId outputId, qreal refreshHz, FrameRequestCallback onRequestFrame)
    : m_outputId(outputId)
    , m_refreshHz(refreshHz > 0.0 ? refreshHz : 60.0)
    , m_onRequestFrame(std::move(onRequestFrame))
{
}

void OutputClock::tick(std::uint64_t nowNs, qreal refreshHz) noexcept
{
    const auto next = std::chrono::nanoseconds(static_cast<std::chrono::nanoseconds::rep>(nowNs));
    if (next > m_now) {
        m_now = next;
    }
    if (refreshHz > 0.0) {
        m_refreshHz = refreshHz;
    }
    m_frameRequested = false;
}

void OutputClock::requestFrame()
{
    if (m_frameRequested) {
        return;
    }
    m_frameRequested = true;
    if (m_onRequestFrame) {
        m_onRequestFrame(m_outputId);
    }
}

MotionRuntime::MotionRuntime()
    : m_curveLoader(m_curveRegistry)
    , m_fallbackClock(std::make_unique<OutputClock>(OutputId{}, 60.0, [this](OutputId id) {
        if (m_onFrameRequest) {
            m_onFrameRequest(id);
        }
    }))
{
}

MotionRuntime::~MotionRuntime() = default;

void MotionRuntime::setFrameRequestCallback(FrameRequestCallback callback)
{
    m_onFrameRequest = std::move(callback);
}

void MotionRuntime::attachCompositor(Compositor& compositor)
{
    m_compositor = &compositor;
    const MotionHooks hooks{
        this,
        &MotionRuntime::handleTickOutputClock,
        &MotionRuntime::handleStartTrack,
        &MotionRuntime::handleStartValueTrack,
        &MotionRuntime::handleRetargetTrack,
        &MotionRuntime::handleStepTrack,
        &MotionRuntime::handleDestroyTrack,
        &MotionRuntime::handleOutputRemoved,
        &MotionRuntime::handleAdvanceStripAnimations,
        &MotionRuntime::handleCancelStripAnimations,
    };
    compositor.setMotionHooks(hooks);
}

void MotionRuntime::detachCompositor(Compositor& compositor)
{
    for (auto& [oid, entry] : m_stripEntries) {
        if (entry.pushedToCompositor) {
            compositor.clearOutputStripScrollState(oid);
            entry.pushedToCompositor = false;
        }
    }
    m_stripEntries.clear();
    compositor.setMotionHooks(MotionHooks{});
    if (m_compositor == &compositor) {
        m_compositor = nullptr;
    }
    m_tracks.clear();
    m_viewMotionOverrides.clear();
}

OutputClock& MotionRuntime::syncOutputClockFromCompositor(OutputId outputId)
{
    OutputClock& clock = ensureOutputClock(outputId);
    if (m_compositor) {
        double hz = 60.0;
        if (const OutputHot* const oh = m_compositor->outputs().hot(outputId); oh && oh->refreshMilliHz > 0) {
            hz = static_cast<double>(oh->refreshMilliHz) / 1000.0;
        }
        tickOutputClock(outputId, m_compositor->currentMonotonicNs(), hz);
    }
    return clock;
}

bool MotionRuntime::reducedMotion() const noexcept
{
    return m_reducedMotion || (m_compositor && m_compositor->isReducedMotion());
}

OutputClock& MotionRuntime::ensureOutputClock(OutputId outputId, qreal refreshHz)
{
    if (!outputId.isValid()) {
        return *m_fallbackClock;
    }
    if (const auto it = m_outputClocks.find(outputId); it != m_outputClocks.end()) {
        return *it->second;
    }
    auto clock = std::make_unique<OutputClock>(outputId, refreshHz, [this](OutputId id) {
        if (m_onFrameRequest) {
            m_onFrameRequest(id);
        }
    });
    OutputClock& ref = *clock;
    m_outputClocks.emplace(outputId, std::move(clock));
    return ref;
}

OutputClock* MotionRuntime::outputClock(OutputId outputId) noexcept
{
    if (!outputId.isValid()) {
        return m_fallbackClock.get();
    }
    const auto it = m_outputClocks.find(outputId);
    return it != m_outputClocks.end() ? it->second.get() : nullptr;
}

const OutputClock* MotionRuntime::outputClock(OutputId outputId) const noexcept
{
    if (!outputId.isValid()) {
        return m_fallbackClock.get();
    }
    const auto it = m_outputClocks.find(outputId);
    return it != m_outputClocks.end() ? it->second.get() : nullptr;
}

void MotionRuntime::tickOutputClock(OutputId outputId, std::uint64_t nowNs, qreal refreshHz)
{
    PHOSPHOR_ZONE_SCOPED_N("MotionRuntime::tickOutputClock");
    OutputClock& clock = ensureOutputClock(outputId, refreshHz);
    clock.tick(nowNs, refreshHz);
    if (outputId.isValid()) {
        m_fallbackClock->tick(nowNs, refreshHz);
    }
}

void MotionRuntime::removeOutputClock(OutputId outputId)
{
    if (!outputId.isValid()) {
        return;
    }
    // Rebind any tracks running on the departing output to the fallback clock before erasing.
    for (auto& [id, track] : m_tracks) {
        if (track.output == outputId) {
            (void)track.value.rebindClock(m_fallbackClock.get());
            track.output = OutputId{};
        }
    }
    m_stripEntries.erase(outputId);
    m_outputClocks.erase(outputId);
}

QString MotionRuntime::eventPathForKind(MotionEventKind kind)
{
    switch (kind) {
    case MotionEventKind::WindowOpen:
        return PhosphorAnimation::ProfilePaths::WindowOpen;
    case MotionEventKind::WindowClose:
        return PhosphorAnimation::ProfilePaths::WindowClose;
    case MotionEventKind::WindowMinimize:
    case MotionEventKind::WindowUnminimize:
        return PhosphorAnimation::ProfilePaths::WindowMinimize;
    case MotionEventKind::WindowFocus:
        return PhosphorAnimation::ProfilePaths::WindowFocus;
    case MotionEventKind::WindowLayoutSwitch:
        return PhosphorAnimation::ProfilePaths::WindowLayoutSwitch;
    case MotionEventKind::WindowPlaceIn:
        return PhosphorAnimation::ProfilePaths::WindowPlaceIn;
    case MotionEventKind::WindowPlaceOut:
        return PhosphorAnimation::ProfilePaths::WindowPlaceOut;
    case MotionEventKind::WorkspaceSwitch:
    case MotionEventKind::WorkspaceCube:
        return PhosphorAnimation::ProfilePaths::DesktopSwitch;
    case MotionEventKind::WorkspaceOverview:
    case MotionEventKind::DesktopPeek:
        return PhosphorAnimation::ProfilePaths::DesktopPeek;
    case MotionEventKind::ScrollingView:
        return PhosphorAnimation::ProfilePaths::ScrollingView;
    case MotionEventKind::ScrollingTabSwitch:
        return PhosphorAnimation::ProfilePaths::ScrollingTabSwitch;
    }
    return PhosphorAnimation::ProfilePaths::Global;
}

void MotionRuntime::setViewMotionOverrides(ViewId viewId, QHash<QString, EventMotionOverride> overrides)
{
    if (!viewId.isValid()) {
        return;
    }
    if (overrides.isEmpty()) {
        m_viewMotionOverrides.erase(viewId);
        return;
    }
    m_viewMotionOverrides[viewId] = std::move(overrides);
}

void MotionRuntime::clearViewMotionOverrides(ViewId viewId)
{
    m_viewMotionOverrides.erase(viewId);
}

void MotionRuntime::loadMotionProfileTreeFromVariantMap(const QVariantMap& map)
{
    if (map.isEmpty()) {
        m_profileTree = PhosphorAnimation::ProfileTree{};
        return;
    }
    const QJsonObject obj = QJsonObject::fromVariantMap(map);
    m_profileTree = PhosphorAnimation::ProfileTree::fromJson(obj, m_curveRegistry);
}

void MotionRuntime::loadMotionProfileTreeFromJson(const QString& json)
{
    if (json.trimmed().isEmpty()) {
        m_profileTree = PhosphorAnimation::ProfileTree{};
        return;
    }
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(json.toUtf8(), &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        return;
    }
    m_profileTree = PhosphorAnimation::ProfileTree::fromJson(doc.object(), m_curveRegistry);
}

namespace {

/// Whether the user gave the movement @p eventPath a time of its own in the effects section.
bool hasOwnTime(const EffectsConfig& effects, const QString& eventPath)
{
    const EffectsConfig defaults;
    return eventPath == PhosphorAnimation::ProfilePaths::WindowLayoutSwitch
        ? effects.layoutTransitionMs != defaults.layoutTransitionMs
        : effects.workspaceSwitchMs != defaults.workspaceSwitchMs;
}

bool isMovementPath(const QString& eventPath)
{
    return eventPath == PhosphorAnimation::ProfilePaths::WindowLayoutSwitch
        || eventPath == PhosphorAnimation::ProfilePaths::DesktopSwitch
        || eventPath == PhosphorAnimation::ProfilePaths::DesktopPeek;
}

} // namespace

std::shared_ptr<const PhosphorAnimation::Curve> MotionRuntime::flowSpring()
{
    return std::make_shared<PhosphorAnimation::Spring>(18.0, 0.8);
}

PhosphorAnimation::Profile MotionRuntime::resolveProfile(const QString& eventPath,
                                                         std::uint32_t fallbackDurationMs) const
{
    return resolveProfileForView(ViewId{}, eventPath, fallbackDurationMs);
}

PhosphorAnimation::Profile MotionRuntime::resolveProfileForView(ViewId viewId, const QString& eventPath,
                                                                std::uint32_t fallbackDurationMs) const
{
    PhosphorAnimation::Profile base = m_profileTree.baseline();
    if (!base.duration.has_value() || *base.duration <= 0.0) {
        base.duration = static_cast<qreal>(std::max<std::uint32_t>(1u, fallbackDurationMs));
    }
    const auto timedCurve = base.curve;
    if (m_movementCurve && isMovementPath(eventPath)
        && !(m_compositor && hasOwnTime(m_compositor->effectsConfig(), eventPath))
        && !m_profileTree.overlayChainOnto(eventPath, PhosphorAnimation::Profile{}).duration.has_value()) {
        base.curve = m_movementCurve;
    }
    PhosphorAnimation::Profile profile = m_profileTree.overlayChainOnto(eventPath, base);

    if (viewId.isValid()) {
        if (const auto vit = m_viewMotionOverrides.find(viewId); vit != m_viewMotionOverrides.end()) {
            const auto& ovMap = vit->second;
            bool appliedDuration = false;
            bool appliedCurve = false;
            // Walk from eventPath up to parent categories so child timing and parent curve overrides compose.
            for (QString p = eventPath; !p.isEmpty() && !(appliedDuration && appliedCurve);
                 p = PhosphorAnimation::ProfilePaths::parentPath(p)) {
                const auto oit = ovMap.constFind(p);
                if (oit == ovMap.cend()) {
                    continue;
                }
                if (!appliedDuration && oit->durationMs.has_value() && std::isfinite(*oit->durationMs)
                    && *oit->durationMs > 0.0) {
                    profile.duration = std::clamp(*oit->durationMs, 50.0, 2000.0);
                    appliedDuration = true;
                }
                if (!appliedCurve && oit->curveSpec.has_value() && !oit->curveSpec->isEmpty()) {
                    if (auto curve = m_curveRegistry.tryCreate(*oit->curveSpec)) {
                        profile.curve = std::move(curve);
                        appliedCurve = true;
                    }
                }
            }
            if (appliedDuration && !appliedCurve && profile.curve == m_movementCurve) {
                // A spring has no duration, so a rule with a time of its own gets the curve that has one.
                profile.curve = timedCurve;
            }
        }
    }

    profile = profile.withDefaults();
    if (reducedMotion()) {
        if (profile.curve && profile.curve->typeId() == QLatin1String("spring")) {
            if (const auto* sp = dynamic_cast<const PhosphorAnimation::Spring*>(profile.curve.get())) {
                const qreal clampedOmega = std::max<qreal>(60.0, sp->omega);
                const qreal clampedZeta = std::max<qreal>(1.0, sp->zeta);
                profile.curve = std::make_shared<PhosphorAnimation::Spring>(clampedOmega, clampedZeta);
            }
        }
        if (profile.duration.has_value() && *profile.duration > static_cast<qreal>(kReducedMotionFadeMs)) {
            profile.duration = static_cast<qreal>(kReducedMotionFadeMs);
        }
    }
    return profile;
}

PhosphorAnimationShaders::ShaderProfile MotionRuntime::resolveShaderProfile(const QString& eventPath) const
{
    return m_shaderProfileTree.resolve(eventPath);
}

int MotionRuntime::loadCurvesFromDirectory(const QString& directory, PhosphorAnimation::LiveReload liveReload)
{
    return m_curveLoader.loadFromDirectory(directory, liveReload);
}

void MotionRuntime::runStaggered(int count, PhosphorAnimation::SequenceMode mode, int staggerIntervalMs,
                                 const std::function<void(int)>& applyFn, const std::function<void()>& onComplete)
{
    PhosphorAnimation::applyStaggeredOrImmediate(&m_staggerContext, count, mode, staggerIntervalMs, applyFn,
                                                 onComplete);
}

std::uint64_t MotionRuntime::startTrack(OutputId outputId, const QString& eventPath, std::uint32_t fallbackDurationMs,
                                        double fromValue, double toValue, ViewId viewId)
{
    OutputClock& clock = ensureOutputClock(outputId);
    PhosphorAnimation::MotionSpec<double> spec;
    spec.clock = &clock;
    spec.profile = resolveProfileForView(viewId, eventPath, fallbackDurationMs);

    Track track;
    track.output = outputId;
    track.eventPath = eventPath;
    if (!track.value.start(fromValue, toValue, std::move(spec))) {
        return 0;
    }
    // Anchor the segment start timestamp at the current clock reading so the first advance()
    // at a later page-flip timestamp measures elapsed time from creation.
    (void)track.value.advance();

    const std::uint64_t id = m_nextTrackId++;
    m_tracks.emplace(id, std::move(track));
    return id;
}

std::uint64_t MotionRuntime::startTrack(OutputId outputId, MotionEventKind eventKind, std::uint32_t fallbackDurationMs,
                                        ViewId viewId)
{
    return startTrack(outputId, eventPathForKind(eventKind), fallbackDurationMs, 0.0, 1.0, viewId);
}

std::uint64_t MotionRuntime::startValueTrack(OutputId outputId, MotionEventKind eventKind,
                                             std::uint32_t fallbackDurationMs, double fromValue, double toValue,
                                             ViewId viewId)
{
    OutputClock& clock = ensureOutputClock(outputId);
    const QString eventPath = eventPathForKind(eventKind);
    PhosphorAnimation::MotionSpec<double> spec;
    spec.clock = &clock;
    spec.profile = resolveProfileForView(viewId, eventPath, fallbackDurationMs);
    if (eventKind == MotionEventKind::WorkspaceCube && (!spec.profile.curve || !spec.profile.curve->isStateful())) {
        // Use a velocity-preserving spring when no stateful curve overrides the cube event path.
        const qreal omega = reducedMotion() ? 60.0 : 18.0;
        const qreal zeta = reducedMotion() ? 1.0 : 0.90;
        spec.profile.curve = std::make_shared<PhosphorAnimation::Spring>(omega, zeta);
    }

    Track track;
    track.output = outputId;
    track.eventPath = eventPath;
    if (!track.value.start(fromValue, toValue, std::move(spec))) {
        return 0;
    }
    (void)track.value.advance();

    const std::uint64_t id = m_nextTrackId++;
    m_tracks.emplace(id, std::move(track));
    return id;
}

bool MotionRuntime::retargetTrack(std::uint64_t trackId, double newTarget, PhosphorAnimation::RetargetPolicy policy)
{
    const auto it = m_tracks.find(trackId);
    if (it == m_tracks.end()) {
        return false;
    }
    return it->second.value.retarget(newTarget, policy);
}

bool MotionRuntime::rebindTrackOutput(std::uint64_t trackId, OutputId newOutputId)
{
    const auto it = m_tracks.find(trackId);
    if (it == m_tracks.end()) {
        return false;
    }
    OutputClock& nextClock = ensureOutputClock(newOutputId);
    it->second.value.rebindClock(&nextClock);
    it->second.output = newOutputId;
    return true;
}

bool MotionRuntime::stepTrack(std::uint64_t trackId, float& outProgress, bool& outActive)
{
    PHOSPHOR_ZONE_SCOPED_N("MotionRuntime::stepTrack");
    const auto it = m_tracks.find(trackId);
    if (it == m_tracks.end()) {
        return false;
    }
    it->second.value.advance();
    const bool running = it->second.value.isAnimating();
    const double val = it->second.value.value();
    outProgress = std::isfinite(val) ? static_cast<float>(val) : 1.0f;
    outActive = running;
    return true;
}

void MotionRuntime::destroyTrack(std::uint64_t trackId)
{
    m_tracks.erase(trackId);
}

bool MotionRuntime::applyStripBatchDelta(OutputId outputId, double deltaPx, bool verticalAxis,
                                         const RectI& workAreaLogical)
{
    if (!outputId.isValid() || !std::isfinite(deltaPx) || std::abs(deltaPx) < 1e-3) {
        return false;
    }
    const double clampedDelta = std::clamp(deltaPx, -kMaxStripDeltaPx, kMaxStripDeltaPx);
    StripEntry& entry = m_stripEntries[outputId];
    entry.output = outputId;
    if (!workAreaLogical.isEmpty()) {
        entry.workAreaLogical = workAreaLogical;
    }

    // An axis mismatch cancels any in-flight leg or interactive pan cleanly rather than retargeting across axes.
    if ((entry.liveLeg || entry.interactivePan) && entry.verticalAxis != verticalAxis) {
        entry.animatedView.cancel();
        entry.liveLeg = false;
        entry.fading = false;
        entry.interactivePan = false;
        entry.interactivePanOffset = 0.0;
        entry.sampler.reset();
    }
    entry.verticalAxis = verticalAxis;

    const double panResidual = entry.interactivePan ? std::exchange(entry.interactivePanOffset, 0.0) : 0.0;
    entry.interactivePan = false;

    const double prevCommitted = entry.committedView;
    entry.committedView += clampedDelta;
    OutputClock& clock = syncOutputClockFromCompositor(outputId);

    if (entry.liveLeg && entry.animatedView.isAnimating()) {
        // Compensate the committed step jump so velocity smoothing sees only spring motion.
        entry.sampler.compensateBatchJump(clampedDelta);
        if (entry.animatedView.retarget(entry.committedView, PhosphorAnimation::RetargetPolicy::PreserveVelocity)) {
            entry.fading = false;
            clock.requestFrame();
            return true;
        }
        // retarget() returned false because animatedView is already at committedView
        // (e.g., interactive pan landed directly on the committed column): stop the leg
        // here rather than falling through and replaying a fresh slide from prevCommitted.
        entry.animatedView.cancel();
        entry.liveLeg = false;
        entry.fading = false;
        entry.sampler.reset();
        if (m_compositor && entry.pushedToCompositor) {
            m_compositor->clearOutputStripScrollState(outputId);
            entry.pushedToCompositor = false;
        }
        return false;
    }

    // Fresh scrolling leg (folding any residual interactive pan offset so there is zero jump).
    entry.sampler.reset();
    entry.legSeed = static_cast<float>(std::fmod(static_cast<double>(m_stripSeedCounter++) * 0.6180339887498949, 1.0));
    entry.frameCounter = 0;

    PhosphorAnimation::MotionSpec<double> spec;
    spec.clock = &clock;
    spec.profile = resolveProfile(PhosphorAnimation::ProfilePaths::ScrollingView, 220);
    if (!spec.profile.curve) {
        spec.profile.curve = std::make_shared<PhosphorAnimation::Spring>(18.0, 0.85);
    }
    if (!entry.animatedView.start(prevCommitted - panResidual, entry.committedView, std::move(spec))) {
        entry.liveLeg = false;
        return false;
    }
    (void)entry.animatedView.advance();
    entry.liveLeg = entry.animatedView.isAnimating();
    entry.fading = false;
    clock.requestFrame();
    return entry.liveLeg;
}

void MotionRuntime::applyStripImmediateDelta(OutputId outputId, double deltaPx, bool verticalAxis,
                                             const RectI& workAreaLogical)
{
    if (!outputId.isValid() || !std::isfinite(deltaPx)) {
        return;
    }
    const double clampedDelta = std::clamp(deltaPx, -kMaxStripDeltaPx, kMaxStripDeltaPx);
    StripEntry& entry = m_stripEntries[outputId];
    entry.output = outputId;
    entry.verticalAxis = verticalAxis;
    if (!workAreaLogical.isEmpty()) {
        entry.workAreaLogical = workAreaLogical;
    }
    entry.committedView += clampedDelta;
    if (entry.liveLeg || entry.fading || entry.interactivePan) {
        entry.animatedView.cancel();
        entry.liveLeg = false;
        entry.fading = false;
        entry.interactivePan = false;
        entry.interactivePanOffset = 0.0;
        entry.sampler.reset();
    }
}

void MotionRuntime::beginStripInteractivePan(OutputId outputId, bool verticalAxis, const RectI& workAreaLogical)
{
    if (!outputId.isValid()) {
        return;
    }
    StripEntry& entry = m_stripEntries[outputId];
    entry.output = outputId;
    if (!workAreaLogical.isEmpty()) {
        entry.workAreaLogical = workAreaLogical;
    }
    const bool enteringPan = !entry.interactivePan;
    if (entry.verticalAxis != verticalAxis) {
        entry.animatedView.cancel();
        entry.liveLeg = false;
        entry.fading = false;
        entry.committedView = 0.0;
        entry.interactivePanOffset = 0.0;
        entry.sampler.reset();
        entry.verticalAxis = verticalAxis;
    } else if (entry.liveLeg && entry.animatedView.isAnimating()) {
        // Capture current in-flight spring offset so grabbing the strip mid-flight has zero jump.
        entry.interactivePanOffset = entry.committedView - entry.animatedView.value();
        entry.animatedView.cancel();
        entry.liveLeg = false;
        entry.fading = false;
        entry.sampler.reset();
    } else if (enteringPan) {
        entry.interactivePanOffset = 0.0;
        entry.fading = false;
        entry.sampler.reset();
    }
    if (enteringPan) {
        entry.legSeed =
            static_cast<float>(std::fmod(static_cast<double>(m_stripSeedCounter++) * 0.6180339887498949, 1.0));
        entry.frameCounter = 0;
    }
    entry.interactivePan = true;
}

void MotionRuntime::updateStripInteractivePan(OutputId outputId, double panDeltaAlongAxisPx)
{
    if (!outputId.isValid() || !std::isfinite(panDeltaAlongAxisPx) || std::abs(panDeltaAlongAxisPx) < 1e-6) {
        return;
    }
    const auto it = m_stripEntries.find(outputId);
    if (it == m_stripEntries.end() || !it->second.interactivePan) {
        return;
    }
    StripEntry& entry = it->second;
    entry.interactivePanOffset =
        std::clamp(entry.interactivePanOffset - panDeltaAlongAxisPx, -kMaxStripDeltaPx, kMaxStripDeltaPx);
    OutputClock& clock = ensureOutputClock(outputId);
    if (m_compositor) {
        StripScrollState ss;
        ss.output = outputId;
        ss.workAreaLogical = entry.workAreaLogical;
        ss.offsetLogicalPx = entry.interactivePanOffset;
        ss.velocityLogicalPxPerSec = 0.0;
        ss.timeSeconds = static_cast<float>(static_cast<double>(entry.sampler.timeAccumMs) / 1000.0);
        ss.legSeed = entry.legSeed;
        ss.frameCounter = entry.frameCounter++;
        ss.verticalAxis = entry.verticalAxis;
        ss.active = true;
        m_compositor->setOutputStripScrollState(outputId, ss);
        entry.pushedToCompositor = true;
    }
    clock.requestFrame();
}

void MotionRuntime::endStripInteractivePan(OutputId outputId)
{
    const auto it = m_stripEntries.find(outputId);
    if (it == m_stripEntries.end() || !it->second.interactivePan) {
        return;
    }
    StripEntry& entry = it->second;
    entry.interactivePan = false;
    const double residual = std::exchange(entry.interactivePanOffset, 0.0);
    if (std::abs(residual) < 1e-3 || (m_compositor && !m_compositor->effectsConfig().animationsEnabled)) {
        if (m_compositor && entry.pushedToCompositor) {
            m_compositor->clearOutputStripScrollState(outputId);
            entry.pushedToCompositor = false;
        }
        return;
    }

    OutputClock& clock = syncOutputClockFromCompositor(outputId);

    entry.sampler.reset();
    entry.legSeed = static_cast<float>(std::fmod(static_cast<double>(m_stripSeedCounter++) * 0.6180339887498949, 1.0));
    entry.frameCounter = 0;

    PhosphorAnimation::MotionSpec<double> spec;
    spec.clock = &clock;
    spec.profile = resolveProfile(PhosphorAnimation::ProfilePaths::ScrollingView, 220);
    if (!spec.profile.curve) {
        spec.profile.curve = std::make_shared<PhosphorAnimation::Spring>(18.0, 0.85);
    }
    spec.retargetPolicy = PhosphorAnimation::RetargetPolicy::PreserveVelocity;
    // Start at the current rendered view (committedView - residual) targeting committedView:
    // if commitScrollPan snaps back, the strip glides back to 0; if commitScrollPan commits a
    // column change, applyStripBatchDelta() retargets this live leg continuously with zero jump.
    if (!entry.animatedView.start(entry.committedView - residual, entry.committedView, std::move(spec))) {
        entry.liveLeg = false;
        if (m_compositor && entry.pushedToCompositor) {
            m_compositor->clearOutputStripScrollState(outputId);
            entry.pushedToCompositor = false;
        }
        return;
    }
    (void)entry.animatedView.advance();
    entry.liveLeg = entry.animatedView.isAnimating();
    entry.fading = false;
    clock.requestFrame();
}

void MotionRuntime::cancelStripInteractivePan(OutputId outputId)
{
    endStripInteractivePan(outputId);
}

bool MotionRuntime::isStripInteractivePanning(OutputId outputId) const noexcept
{
    const auto it = m_stripEntries.find(outputId);
    return it != m_stripEntries.end() && it->second.interactivePan;
}

double MotionRuntime::stripOffsetForOutput(OutputId outputId) const noexcept
{
    const auto it = m_stripEntries.find(outputId);
    if (it == m_stripEntries.end()) {
        return 0.0;
    }
    if (it->second.interactivePan) {
        return it->second.interactivePanOffset;
    }
    if (!it->second.liveLeg) {
        return 0.0;
    }
    return it->second.committedView - it->second.animatedView.value();
}

bool MotionRuntime::hasActiveStripAnimations() const noexcept
{
    for (const auto& [oid, entry] : m_stripEntries) {
        if (entry.interactivePan || entry.liveLeg || entry.fading) {
            return true;
        }
    }
    return false;
}

void MotionRuntime::forgetStripOutput(OutputId outputId)
{
    if (const auto it = m_stripEntries.find(outputId); it != m_stripEntries.end()) {
        if (m_compositor && it->second.pushedToCompositor) {
            m_compositor->clearOutputStripScrollState(outputId);
        }
        m_stripEntries.erase(it);
    }
}

bool MotionRuntime::advanceStripAnimations(Compositor& compositor, std::uint64_t nowNs)
{
    PHOSPHOR_ZONE_SCOPED_N("MotionRuntime::advanceStripAnimations");
    const std::int64_t nowMs = static_cast<std::int64_t>(nowNs / 1'000'000ULL);
    bool anyActive = false;

    for (auto& [oid, entry] : m_stripEntries) {
        if (!entry.interactivePan && !entry.liveLeg && !entry.fading && !entry.pushedToCompositor) {
            continue;
        }
        if (entry.interactivePan) {
            const double offsetPx = entry.interactivePanOffset;
            const double velPx = entry.sampler.sampleLive(offsetPx, nowMs);
            StripScrollState ss;
            ss.output = oid;
            ss.workAreaLogical = entry.workAreaLogical;
            ss.offsetLogicalPx = offsetPx;
            ss.velocityLogicalPxPerSec = velPx;
            ss.timeSeconds = static_cast<float>(static_cast<double>(entry.sampler.timeAccumMs) / 1000.0);
            ss.legSeed = entry.legSeed;
            ss.frameCounter = entry.frameCounter++;
            ss.verticalAxis = entry.verticalAxis;
            ss.active = true;
            compositor.setOutputStripScrollState(oid, ss);
            entry.pushedToCompositor = true;
            anyActive = true;
            continue;
        }
        if (entry.liveLeg || entry.fading) {
            if (const OutputHot* const oh = compositor.outputs().hot(oid)) {
                const double hz = oh->refreshMilliHz > 0 ? (static_cast<double>(oh->refreshMilliHz) / 1000.0) : 60.0;
                tickOutputClock(oid, nowNs, hz);
            }
        }

        if (entry.liveLeg) {
            entry.animatedView.advance();
            if (entry.animatedView.isAnimating()) {
                const double offsetPx = entry.committedView - entry.animatedView.value();
                const double velPx = entry.sampler.sampleLive(offsetPx, nowMs);
                StripScrollState ss;
                ss.output = oid;
                ss.workAreaLogical = entry.workAreaLogical;
                ss.offsetLogicalPx = offsetPx;
                ss.velocityLogicalPxPerSec = velPx;
                ss.timeSeconds = static_cast<float>(static_cast<double>(entry.sampler.timeAccumMs) / 1000.0);
                ss.legSeed = entry.legSeed;
                ss.frameCounter = entry.frameCounter++;
                ss.verticalAxis = entry.verticalAxis;
                ss.active = true;
                compositor.setOutputStripScrollState(oid, ss);
                entry.pushedToCompositor = true;
                anyActive = true;
                continue;
            }
            entry.liveLeg = false;
            entry.fading = entry.sampler.holdsAfterSettle(nowMs);
        }

        if (entry.fading) {
            if (entry.sampler.holdsAfterSettle(nowMs)) {
                const double velPx = entry.sampler.sampleSettleFade(nowMs);
                if (std::abs(velPx) > 1e-3) {
                    StripScrollState ss;
                    ss.output = oid;
                    ss.workAreaLogical = entry.workAreaLogical;
                    ss.offsetLogicalPx = 0.0;
                    ss.velocityLogicalPxPerSec = velPx;
                    ss.timeSeconds = static_cast<float>(static_cast<double>(entry.sampler.timeAccumMs) / 1000.0);
                    ss.legSeed = entry.legSeed;
                    ss.frameCounter = entry.frameCounter++;
                    ss.verticalAxis = entry.verticalAxis;
                    ss.active = true;
                    compositor.setOutputStripScrollState(oid, ss);
                    entry.pushedToCompositor = true;
                    anyActive = true;
                    continue;
                }
            }
            entry.fading = false;
        }

        if (entry.pushedToCompositor) {
            compositor.clearOutputStripScrollState(oid);
            entry.pushedToCompositor = false;
        }
    }

    return anyActive;
}

void MotionRuntime::handleTickOutputClock(void* ud, OutputId outputId, std::uint64_t nowNs, double refreshHz)
{
    if (auto* self = static_cast<MotionRuntime*>(ud)) {
        self->tickOutputClock(outputId, nowNs, refreshHz);
    }
}

std::uint64_t MotionRuntime::handleStartTrack(void* ud, OutputId outputId, MotionEventKind kind,
                                              std::uint32_t durationMs, ViewId viewId)
{
    auto* self = static_cast<MotionRuntime*>(ud);
    return self ? self->startTrack(outputId, kind, durationMs, viewId) : 0;
}

std::uint64_t MotionRuntime::handleStartValueTrack(void* ud, OutputId outputId, MotionEventKind kind,
                                                   std::uint32_t durationMs, double fromValue, double toValue,
                                                   ViewId viewId)
{
    auto* self = static_cast<MotionRuntime*>(ud);
    return self ? self->startValueTrack(outputId, kind, durationMs, fromValue, toValue, viewId) : 0;
}

bool MotionRuntime::handleRetargetTrack(void* ud, std::uint64_t trackId, double newTarget)
{
    auto* self = static_cast<MotionRuntime*>(ud);
    return self ? self->retargetTrack(trackId, newTarget, PhosphorAnimation::RetargetPolicy::PreserveVelocity) : false;
}

bool MotionRuntime::handleStepTrack(void* ud, std::uint64_t trackId, float* outProgress, bool* outActive)
{
    auto* self = static_cast<MotionRuntime*>(ud);
    if (!self || !outProgress || !outActive) {
        return false;
    }
    return self->stepTrack(trackId, *outProgress, *outActive);
}

void MotionRuntime::handleDestroyTrack(void* ud, std::uint64_t trackId)
{
    if (auto* self = static_cast<MotionRuntime*>(ud)) {
        self->destroyTrack(trackId);
    }
}

void MotionRuntime::handleOutputRemoved(void* ud, OutputId outputId)
{
    if (auto* self = static_cast<MotionRuntime*>(ud)) {
        self->removeOutputClock(outputId);
    }
}

void MotionRuntime::handleAdvanceStripAnimations(void* ud, std::uint64_t nowNs)
{
    if (auto* self = static_cast<MotionRuntime*>(ud); self && self->m_compositor) {
        (void)self->advanceStripAnimations(*self->m_compositor, nowNs);
    }
}

void MotionRuntime::handleCancelStripAnimations(void* ud)
{
    if (auto* self = static_cast<MotionRuntime*>(ud)) {
        self->cancelNonInteractiveStripAnimations();
    }
}

void MotionRuntime::cancelNonInteractiveStripAnimations()
{
    for (auto& [oid, entry] : m_stripEntries) {
        if (entry.interactivePan) {
            continue;
        }
        entry.animatedView.cancel();
        entry.liveLeg = false;
        entry.fading = false;
        entry.sampler.reset();
        if (m_compositor && entry.pushedToCompositor) {
            m_compositor->clearOutputStripScrollState(oid);
            entry.pushedToCompositor = false;
        }
    }
}

} // namespace Phosphor
