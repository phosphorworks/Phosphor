// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <gpu/MotionRuntime.h>

#include <core/Compositor.h>

#include <algorithm>
#include <cmath>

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
    const MotionHooks hooks{
        this,
        &MotionRuntime::handleTickOutputClock,
        &MotionRuntime::handleStartTrack,
        &MotionRuntime::handleRetargetTrack,
        &MotionRuntime::handleStepTrack,
        &MotionRuntime::handleDestroyTrack,
        &MotionRuntime::handleOutputRemoved,
    };
    compositor.setMotionHooks(hooks);
}

void MotionRuntime::detachCompositor(Compositor& compositor)
{
    compositor.setMotionHooks(MotionHooks{});
    m_tracks.clear();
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

PhosphorAnimation::Profile MotionRuntime::resolveProfile(const QString& eventPath,
                                                         std::uint32_t fallbackDurationMs) const
{
    PhosphorAnimation::Profile base = m_profileTree.baseline();
    if (!base.duration.has_value() || *base.duration <= 0.0) {
        base.duration = static_cast<qreal>(std::max<std::uint32_t>(1u, fallbackDurationMs));
    }
    PhosphorAnimation::Profile profile = m_profileTree.overlayChainOnto(eventPath, base).withDefaults();
    if (m_reducedMotion && profile.curve && profile.curve->typeId() == QLatin1String("spring")) {
        if (const auto* sp = dynamic_cast<const PhosphorAnimation::Spring*>(profile.curve.get())) {
            const qreal clampedOmega = std::max<qreal>(60.0, sp->omega);
            const qreal clampedZeta = std::max<qreal>(1.0, sp->zeta);
            profile.curve = std::make_shared<PhosphorAnimation::Spring>(clampedOmega, clampedZeta);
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
                                        double fromValue, double toValue)
{
    OutputClock& clock = ensureOutputClock(outputId);
    PhosphorAnimation::MotionSpec<double> spec;
    spec.clock = &clock;
    spec.profile = resolveProfile(eventPath, fallbackDurationMs);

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

std::uint64_t MotionRuntime::startTrack(OutputId outputId, MotionEventKind eventKind, std::uint32_t fallbackDurationMs)
{
    return startTrack(outputId, eventPathForKind(eventKind), fallbackDurationMs, 0.0, 1.0);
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

    // An axis mismatch cancels any in-flight leg cleanly rather than retargeting across axes.
    if (entry.liveLeg && entry.verticalAxis != verticalAxis) {
        entry.animatedView.cancel();
        entry.liveLeg = false;
        entry.fading = false;
        entry.sampler.reset();
    }
    entry.verticalAxis = verticalAxis;

    const double prevCommitted = entry.committedView;
    entry.committedView += clampedDelta;
    OutputClock& clock = ensureOutputClock(outputId);

    if (entry.liveLeg && entry.animatedView.isAnimating()) {
        // Compensate the committed step jump so velocity smoothing sees only spring motion.
        entry.sampler.compensateBatchJump(clampedDelta);
        if (entry.animatedView.retarget(entry.committedView, PhosphorAnimation::RetargetPolicy::PreserveVelocity)) {
            entry.fading = false;
            clock.requestFrame();
            return true;
        }
    }

    // Fresh scrolling leg.
    entry.sampler.reset();
    entry.legSeed = static_cast<float>(std::fmod(static_cast<double>(m_stripSeedCounter++) * 0.6180339887498949, 1.0));
    entry.frameCounter = 0;

    PhosphorAnimation::MotionSpec<double> spec;
    spec.clock = &clock;
    spec.profile = resolveProfile(PhosphorAnimation::ProfilePaths::ScrollingView, 220);
    if (!spec.profile.curve) {
        spec.profile.curve = std::make_shared<PhosphorAnimation::Spring>(18.0, 0.85);
    }
    if (!entry.animatedView.start(prevCommitted, entry.committedView, std::move(spec))) {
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
    if (entry.liveLeg || entry.fading) {
        entry.animatedView.cancel();
        entry.liveLeg = false;
        entry.fading = false;
        entry.sampler.reset();
    }
}

double MotionRuntime::stripOffsetForOutput(OutputId outputId) const noexcept
{
    const auto it = m_stripEntries.find(outputId);
    if (it == m_stripEntries.end() || !it->second.liveLeg) {
        return 0.0;
    }
    return it->second.committedView - it->second.animatedView.value();
}

bool MotionRuntime::hasActiveStripAnimations() const noexcept
{
    for (const auto& [oid, entry] : m_stripEntries) {
        if (entry.liveLeg || entry.fading) {
            return true;
        }
    }
    return false;
}

void MotionRuntime::forgetStripOutput(OutputId outputId)
{
    m_stripEntries.erase(outputId);
}

bool MotionRuntime::advanceStripAnimations(Compositor& compositor, std::uint64_t nowNs)
{
    const std::int64_t nowMs = static_cast<std::int64_t>(nowNs / 1'000'000ULL);
    bool anyActive = false;

    for (auto& [oid, entry] : m_stripEntries) {
        if (!entry.liveLeg && !entry.fading && !entry.pushedToCompositor) {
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
                                              std::uint32_t durationMs)
{
    auto* self = static_cast<MotionRuntime*>(ud);
    return self ? self->startTrack(outputId, kind, durationMs) : 0;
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

} // namespace Phosphor
