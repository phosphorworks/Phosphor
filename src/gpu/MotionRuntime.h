// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Effects.h>
#include <core/Handle.h>

#include <PhosphorAnimation/AnimatedValue.h>
#include <PhosphorAnimation/CurveLoader.h>
#include <PhosphorAnimation/CurveRegistry.h>
#include <PhosphorAnimation/IMotionClock.h>
#include <PhosphorAnimation/ProfilePaths.h>
#include <PhosphorAnimation/ProfileTree.h>
#include <PhosphorAnimation/RetargetPolicy.h>
#include <PhosphorAnimation/ShaderProfileTree.h>
#include <PhosphorAnimation/Spring.h>
#include <PhosphorAnimation/StaggerTimer.h>
#include <PhosphorShaders/ShaderPresetStore.h>

#include <QHash>
#include <QObject>
#include <QString>
#include <QVariantMap>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <unordered_map>

namespace Phosphor {

class Compositor;

/**
 * @brief Per-output page-flip motion clock implementing PhosphorAnimation::IMotionClock.
 *
 * Advances monotonically from each output's page-flip or frame tick timestamp and
 * reports its nominal refresh rate in Hz so mixed-refresh outputs stay smooth.
 */
class OutputClock final : public PhosphorAnimation::IMotionClock
{
public:
    using FrameRequestCallback = std::function<void(OutputId)>;

    explicit OutputClock(OutputId outputId, qreal refreshHz = 60.0, FrameRequestCallback onRequestFrame = nullptr);
    ~OutputClock() override = default;

    /// Advance the clock timestamp to @p nowNs (clamped monotonically) and update nominal @p refreshHz.
    void tick(std::uint64_t nowNs, qreal refreshHz) noexcept;

    [[nodiscard]] std::chrono::nanoseconds now() const override
    {
        return m_now;
    }

    [[nodiscard]] qreal refreshRate() const override
    {
        return m_refreshHz;
    }

    void requestFrame() override;

    [[nodiscard]] const void* epochIdentity() const override
    {
        return PhosphorAnimation::IMotionClock::steadyClockEpoch();
    }

    [[nodiscard]] OutputId outputId() const noexcept
    {
        return m_outputId;
    }

    [[nodiscard]] bool frameRequested() const noexcept
    {
        return m_frameRequested;
    }

    void clearFrameRequested() noexcept
    {
        m_frameRequested = false;
    }

private:
    OutputId m_outputId;
    std::chrono::nanoseconds m_now{0};
    qreal m_refreshHz = 60.0;
    bool m_frameRequested = false;
    FrameRequestCallback m_onRequestFrame;
};

/**
 * @brief Compositor motion runtime bridging PhosphorAnimation::Core and Compositor::MotionHooks.
 *
 * Owns per-output OutputClocks, CurveRegistry, CurveLoader, ProfileTree, ShaderProfileTree,
 * ShaderPresetStore, and active AnimatedValue<double> tracks with velocity-preserving retargeting.
 */
class MotionRuntime
{
public:
    using FrameRequestCallback = OutputClock::FrameRequestCallback;

    MotionRuntime();
    ~MotionRuntime();

    MotionRuntime(const MotionRuntime&) = delete;
    MotionRuntime& operator=(const MotionRuntime&) = delete;
    MotionRuntime(MotionRuntime&&) = delete;
    MotionRuntime& operator=(MotionRuntime&&) = delete;

    /// Set callback invoked when an OutputClock requests a repaint frame.
    void setFrameRequestCallback(FrameRequestCallback callback);

    /// Install MotionHooks on @p compositor so effect legs run on PhosphorAnimation::Core.
    void attachCompositor(Compositor& compositor);
    void detachCompositor(Compositor& compositor);

    /// Per-output clock lifecycle.
    OutputClock& ensureOutputClock(OutputId outputId, qreal refreshHz = 60.0);
    [[nodiscard]] OutputClock* outputClock(OutputId outputId) noexcept;
    [[nodiscard]] const OutputClock* outputClock(OutputId outputId) const noexcept;
    void tickOutputClock(OutputId outputId, std::uint64_t nowNs, qreal refreshHz);
    void removeOutputClock(OutputId outputId);

    /// Per-event motion rule override (OverrideAnimationTiming / OverrideAnimationCurve).
    struct EventMotionOverride
    {
        std::optional<double> durationMs;
        std::optional<QString> curveSpec;

        [[nodiscard]] bool operator==(const EventMotionOverride&) const noexcept = default;
    };

    /// Per-view motion rule overrides keyed by ProfilePaths event path.
    void setViewMotionOverrides(ViewId viewId, QHash<QString, EventMotionOverride> overrides);
    void clearViewMotionOverrides(ViewId viewId);

    /// Replace ProfileTree from a Facet/EngineRuntime motionProfileTree QVariantMap or JSON string.
    void loadMotionProfileTreeFromVariantMap(const QVariantMap& map);
    void loadMotionProfileTreeFromJson(const QString& json);

    /// Motion tracks (0.0 -> 1.0 by default, retargetable with PreserveVelocity).
    [[nodiscard]] std::uint64_t startTrack(OutputId outputId, const QString& eventPath,
                                           std::uint32_t fallbackDurationMs, double fromValue = 0.0,
                                           double toValue = 1.0, ViewId viewId = {});
    [[nodiscard]] std::uint64_t startTrack(OutputId outputId, MotionEventKind eventKind,
                                           std::uint32_t fallbackDurationMs, ViewId viewId = {});
    [[nodiscard]] std::uint64_t startValueTrack(OutputId outputId, MotionEventKind eventKind,
                                                std::uint32_t fallbackDurationMs, double fromValue, double toValue,
                                                ViewId viewId = {});
    bool retargetTrack(std::uint64_t trackId, double newTarget,
                       PhosphorAnimation::RetargetPolicy policy = PhosphorAnimation::RetargetPolicy::PreserveVelocity);
    bool rebindTrackOutput(std::uint64_t trackId, OutputId newOutputId);
    bool stepTrack(std::uint64_t trackId, float& outProgress, bool& outActive);
    void destroyTrack(std::uint64_t trackId);
    [[nodiscard]] std::size_t activeTrackCount() const noexcept
    {
        return m_tracks.size();
    }

    /// Resolve a motion or shader profile for @p eventPath (optionally layering @p viewId rule overrides).
    [[nodiscard]] PhosphorAnimation::Profile resolveProfile(const QString& eventPath,
                                                            std::uint32_t fallbackDurationMs = 180) const;
    [[nodiscard]] PhosphorAnimation::Profile resolveProfileForView(ViewId viewId, const QString& eventPath,
                                                                   std::uint32_t fallbackDurationMs = 180) const;
    [[nodiscard]] PhosphorAnimationShaders::ShaderProfile resolveShaderProfile(const QString& eventPath) const;

    /// Load JSON motion curves from @p directory into the owned CurveRegistry.
    int loadCurvesFromDirectory(const QString& directory,
                                PhosphorAnimation::LiveReload liveReload = PhosphorAnimation::LiveReload::Off);

    /// The curve of an event that moves something: a new layout, a workspace switch or the overview. The profile
    /// tree and a window rule replace it. Null gives the curve of the baseline.
    void setMovementCurve(std::shared_ptr<const PhosphorAnimation::Curve> curve)
    {
        m_movementCurve = std::move(curve);
    }
    /// The spring that the design language uses for surfaces that move.
    [[nodiscard]] static std::shared_ptr<const PhosphorAnimation::Curve> flowSpring();

    /// Reduced-motion clamp: clamps springs to omega >= 60 and zeta >= 1.0.
    void setReducedMotion(bool reduced) noexcept
    {
        m_reducedMotion = reduced;
    }
    [[nodiscard]] bool reducedMotion() const noexcept;

    /// Run a staggered or immediate cascade using PhosphorAnimation::applyStaggeredOrImmediate.
    void runStaggered(int count, PhosphorAnimation::SequenceMode mode, int staggerIntervalMs,
                      const std::function<void(int)>& applyFn, const std::function<void()>& onComplete = nullptr);

    /// Scrolling strip view animator (one velocity-preserving spring and StripMotionSampler per strip).
    /// @p partLogical is the part of the output that has the strip, empty for the whole output.
    static constexpr double kMaxStripDeltaPx = 100000.0;
    bool applyStripBatchDelta(const StripId& strip, double deltaPx, bool verticalAxis,
                              const RectI& workAreaLogical = RectI{}, const RectI& partLogical = RectI{});
    void applyStripImmediateDelta(const StripId& strip, double deltaPx, bool verticalAxis,
                                  const RectI& workAreaLogical = RectI{}, const RectI& partLogical = RectI{});
    /// Interactive 1:1 touchpad pan for a scrolling strip (workspace#130).
    /// Captures any in-flight spring offset without discontinuity; endStripInteractivePan()
    /// hands off continuously to the settle spring or a following applyStripBatchDelta().
    void beginStripInteractivePan(const StripId& strip, bool verticalAxis, const RectI& workAreaLogical = RectI{},
                                  const RectI& partLogical = RectI{});
    void updateStripInteractivePan(const StripId& strip, double panDeltaAlongAxisPx);
    void endStripInteractivePan(const StripId& strip);
    void cancelStripInteractivePan(const StripId& strip);
    [[nodiscard]] bool isStripInteractivePanning(const StripId& strip) const noexcept;
    [[nodiscard]] double stripOffset(const StripId& strip) const noexcept;
    [[nodiscard]] bool hasActiveStripAnimations() const noexcept;
    /// The area of the part that the strip moves in, or none when the strip is at rest.
    [[nodiscard]] std::optional<RectI> movingStripPart(const StripId& strip) const noexcept;
    /// Stops one strip, when its part gets another area.
    void forgetStrip(const StripId& strip);
    /// Stops each strip of the output, when the output goes away, gets other parts or shows another workspace.
    void forgetStripOutput(OutputId outputId);
    /// Step all active strip springs and settle fades, pushing updated StripScrollState into @p compositor.
    bool advanceStripAnimations(Compositor& compositor, std::uint64_t nowNs);

    /// Map a Qt-free core MotionEventKind to its ProfilePaths dot-path.
    [[nodiscard]] static QString eventPathForKind(MotionEventKind kind);

    [[nodiscard]] PhosphorAnimation::CurveRegistry& curveRegistry() noexcept
    {
        return m_curveRegistry;
    }
    [[nodiscard]] const PhosphorAnimation::CurveRegistry& curveRegistry() const noexcept
    {
        return m_curveRegistry;
    }
    [[nodiscard]] PhosphorAnimation::ProfileTree& profileTree() noexcept
    {
        return m_profileTree;
    }
    [[nodiscard]] const PhosphorAnimation::ProfileTree& profileTree() const noexcept
    {
        return m_profileTree;
    }
    [[nodiscard]] PhosphorAnimationShaders::ShaderProfileTree& shaderProfileTree() noexcept
    {
        return m_shaderProfileTree;
    }
    [[nodiscard]] const PhosphorAnimationShaders::ShaderProfileTree& shaderProfileTree() const noexcept
    {
        return m_shaderProfileTree;
    }
    [[nodiscard]] PhosphorShaders::ShaderPresetStore& presetStore() noexcept
    {
        return m_presetStore;
    }
    [[nodiscard]] const PhosphorShaders::ShaderPresetStore& presetStore() const noexcept
    {
        return m_presetStore;
    }

private:
    struct Track
    {
        OutputId output;
        QString eventPath;
        PhosphorAnimation::AnimatedValue<double> value;
    };

    static void handleTickOutputClock(void* ud, OutputId outputId, std::uint64_t nowNs, double refreshHz);
    static std::uint64_t handleStartTrack(void* ud, OutputId outputId, MotionEventKind kind, std::uint32_t durationMs,
                                          ViewId viewId);
    static std::uint64_t handleStartValueTrack(void* ud, OutputId outputId, MotionEventKind kind,
                                               std::uint32_t durationMs, double fromValue, double toValue,
                                               ViewId viewId);
    static bool handleRetargetTrack(void* ud, std::uint64_t trackId, double newTarget);
    static bool handleStepTrack(void* ud, std::uint64_t trackId, float* outProgress, bool* outActive);
    static void handleDestroyTrack(void* ud, std::uint64_t trackId);
    static void handleOutputRemoved(void* ud, OutputId outputId);
    static void handleAdvanceStripAnimations(void* ud, std::uint64_t nowNs);
    static void handleCancelStripAnimations(void* ud);
    void cancelNonInteractiveStripAnimations();
    OutputClock& syncOutputClockFromCompositor(OutputId outputId);

    QObject m_staggerContext;
    FrameRequestCallback m_onFrameRequest;
    PhosphorAnimation::CurveRegistry m_curveRegistry;
    PhosphorAnimation::CurveLoader m_curveLoader;
    PhosphorAnimation::ProfileTree m_profileTree;
    std::shared_ptr<const PhosphorAnimation::Curve> m_movementCurve = flowSpring();
    PhosphorAnimationShaders::ShaderProfileTree m_shaderProfileTree;
    PhosphorShaders::ShaderPresetStore m_presetStore;
    Compositor* m_compositor = nullptr;
    bool m_reducedMotion = false;

    struct StripIdHash
    {
        [[nodiscard]] std::size_t operator()(const StripId& strip) const noexcept
        {
            return std::hash<OutputId>{}(strip.output) ^ (std::size_t{strip.part} * 0x9e3779b97f4a7c15ULL);
        }
    };
    struct StripEntry
    {
        double committedView = 0.0;
        PhosphorAnimation::AnimatedValue<double> animatedView;
        StripMotionSampler sampler;
        RectI workAreaLogical;
        RectI partLogical;
        float legSeed = 0.0f;
        std::int32_t frameCounter = 0;
        bool verticalAxis = false;
        bool interactivePan = false;
        double interactivePanOffset = 0.0;
        bool liveLeg = false;
        bool fading = false;
        bool pushedToCompositor = false;
        bool isShownAtRest = false; ///< The state that the compositor has is that of a strip that stands still.
    };

    std::unique_ptr<OutputClock> m_fallbackClock;
    std::unordered_map<OutputId, std::unique_ptr<OutputClock>> m_outputClocks;
    std::uint64_t m_nextTrackId = 1;
    std::unordered_map<std::uint64_t, Track> m_tracks;
    std::unordered_map<ViewId, QHash<QString, EventMotionOverride>> m_viewMotionOverrides;
    /// Gives the compositor the present state of a strip.
    void showStrip(Compositor& compositor, const StripId& strip, StripEntry& entry, double offsetPx, double velocityPx);
    void hideStrip(const StripId& strip, StripEntry& entry);
    /// The same after the layout scrolled, so that no one sees the new layout with the old offset.
    void showLeg(const StripId& strip, StripEntry& entry);

    std::unordered_map<StripId, StripEntry, StripIdHash> m_stripEntries;
    std::uint64_t m_stripSeedCounter = 1;
};

} // namespace Phosphor
