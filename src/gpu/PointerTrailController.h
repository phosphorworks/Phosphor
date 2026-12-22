// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/ShaderParamBlock.h>
#include <core/FramePlan.h>
#include <core/Handle.h>
#include <gpu/ShaderParamDecode.h>
#include <gpu/AsyncShaderBaker.h>

#include <PhosphorPointer/PointerFrameState.h>
#include <PhosphorPointer/PointerHistory.h>
#include <PhosphorPointer/PointerShaderEffect.h>
#include <PhosphorPointer/PointerShaderRegistry.h>
#include <PhosphorShaders/ShaderPresetRegistry.h>
#include <PhosphorSurface/DecorationProfile.h>
#include <PhosphorSurface/DecorationProfileTree.h>

#include <QHash>
#include <QMetaObject>
#include <QRectF>
#include <QString>
#include <QStringList>
#include <QVariantMap>

#include <cstdint>
#include <unordered_map>
#include <vector>

namespace Phosphor {

class Compositor;
class Renderer;

/**
 * @brief Wires all 17 phosphor-shader-packs pointer shaders into Compositor and Renderer.
 *
 * Discovers packs through PointerShaderRegistry and resolves the "pointer" chain through
 * DecorationProfileTree and ShaderPresetRegistry. Bakes packs asynchronously on Renderer::shaderBaker()
 * and tracks per-output PointerHistory from compositor pointer motion and button events. Inflates output
 * damage only while live, toggles software cursor for Layer::Above packs, binds uCursorSprite for
 * needsCursor packs, and stays zero-cost when idle or suppressed while fullscreen.
 */
class PointerTrailController
{
public:
    struct PerformancePolicy
    {
        bool enabled = true;
        bool suppressWhileFullscreen = true;

        [[nodiscard]] bool operator==(const PerformancePolicy&) const noexcept = default;
    };

    PointerTrailController();
    ~PointerTrailController();

    PointerTrailController(const PointerTrailController&) = delete;
    PointerTrailController& operator=(const PointerTrailController&) = delete;
    PointerTrailController(PointerTrailController&&) = delete;
    PointerTrailController& operator=(PointerTrailController&&) = delete;

    /// Attach to @p compositor and @p renderer, installing pointer observer, pre-frame, augment, and device-reset
    /// hooks.
    void attach(Compositor& compositor, Renderer& renderer);
    void detach();

    /// Register pointer pack search directories (e.g. bundled phosphor-shader-packs/packs/pointer).
    void addPackSearchPath(const QString& path,
                           PhosphorFsLoader::LiveReload liveReload = PhosphorFsLoader::LiveReload::Off);
    void addPackSearchPaths(const QStringList& paths,
                            PhosphorFsLoader::LiveReload liveReload = PhosphorFsLoader::LiveReload::Off);

    [[nodiscard]] PhosphorPointerShaders::PointerShaderRegistry& registry() noexcept
    {
        return m_registry;
    }
    [[nodiscard]] const PhosphorPointerShaders::PointerShaderRegistry& registry() const noexcept
    {
        return m_registry;
    }
    [[nodiscard]] PhosphorShaders::ShaderPresetRegistry& presetRegistry() noexcept
    {
        return m_presetRegistry;
    }
    [[nodiscard]] const PhosphorShaders::ShaderPresetRegistry& presetRegistry() const noexcept
    {
        return m_presetRegistry;
    }
    [[nodiscard]] QStringList availablePackIds() const;

    [[nodiscard]] const PhosphorSurfaceShaders::DecorationProfileTree& decorationTree() const noexcept
    {
        return m_decorationTree;
    }
    void setDecorationTree(const PhosphorSurfaceShaders::DecorationProfileTree& tree);

    /// Convenience helper that writes @p profile onto the baseline-isolated "pointer" path of decorationTree().
    void setPointerChain(const PhosphorSurfaceShaders::DecorationProfile& profile);

    [[nodiscard]] const PerformancePolicy& performancePolicy() const noexcept
    {
        return m_policy;
    }
    void setPerformancePolicy(const PerformancePolicy& policy);

    /// Queue asynchronous baking of @p packId on Renderer::shaderBaker(). Returns the program ID (or 0).
    [[nodiscard]] std::uint64_t requestBakePack(const QString& packId);
    /// Queue asynchronous baking of all discovered pointer packs. Returns the number queued.
    [[nodiscard]] int requestBakeAllPacks();

    /// Reset all per-output pointer histories and release cached multipass feedback buffers.
    void resetAllHistories();

    /// Run pre-frame liveness, software-cursor override, and damage updates at @p timestampMs.
    void onPreFrame(std::uint32_t timestampMs);

    /// Augment @p plan with pointer trail passes around the cursor draw item when live.
    void augmentOutputPlan(const Compositor& compositor, OutputFramePlan& plan);

    /// Diagnostic queries and counters for tests and telemetry.
    [[nodiscard]] bool isLiveOnOutput(OutputId outputId) const noexcept;
    [[nodiscard]] bool isSuppressedOnOutput(OutputId outputId) const noexcept;
    [[nodiscard]] QRectF lastDamagePxOnOutput(OutputId outputId) const noexcept;
    [[nodiscard]] std::uint64_t augmentedDrawCount() const noexcept
    {
        return m_augmentedDrawCount;
    }
    [[nodiscard]] std::uint64_t suppressedFrameCount() const noexcept
    {
        return m_suppressedFrameCount;
    }

private:
    struct ResolvedStage
    {
        PhosphorPointerShaders::PointerShaderEffect effect;
        QVariantMap friendlyParams;
        /// friendlyParams translated for the shader, decoded once when the chain resolves.
        ShaderParamBlock params;
        /// uTexture1..3 from the translated parameters.
        std::array<PackTextureRef, PhosphorPointerShaders::PointerShaderContract::kMaxUserTextureSlots> textures;
        double reachLogicalPx = 64.0;
        std::uint64_t programId = 0;
        std::uint64_t programGeneration = 0;
        bool ready = false;
    };

    struct ResolvedChain
    {
        std::vector<ResolvedStage> stages;
        double maxTrailSeconds = 0.0;
        double samplingWindowSeconds = 0.0;
        double maxReachLogicalPx = 0.0;
        bool anyAboveLayer = false;
        bool anyNeedsCursor = false;
        bool anyReady = false;
        bool hasPendingBakes = false;
    };

    struct OutputPointerState
    {
        PhosphorPointerShaders::PointerHistory history;
        double configuredSamplingWindow = -1.0;
        QRectF lastDamagePx;
        qint64 burstStartMs = -1;
        qint64 lastFrameMs = -1;
        std::int32_t frameCounter = 0;
        std::uint64_t cachedPreFrameSerial = 0;
        float cachedTimeDeltaSeconds = 1.0f / 60.0f;
        std::int32_t cachedFrameIdx = 0;
        bool wasLive = false;
        bool suppressed = false;
        std::vector<std::uint64_t> activeMultipassKeys;
    };

    [[nodiscard]] ShaderProgramSpec buildProgramSpec(const PhosphorPointerShaders::PointerShaderEffect& effect) const;
    [[nodiscard]] std::uint64_t ensurePackBaked(const QString& packId);
    [[nodiscard]] const ResolvedChain& ensureResolvedChain();
    void invalidateChainCache() noexcept;
    void bindPackUserTextures(const ResolvedStage& stage, CustomShaderDrawData& outData);
    [[nodiscard]] qint64 unwrapFrameTimeMs(std::uint32_t timestampMs) noexcept;
    [[nodiscard]] qint64 resolveInputTimeMs(std::uint32_t rawTimeMs) noexcept;
    void onPointerMotion(std::uint32_t timeMs, double globalX, double globalY);
    void onPointerWarp(double globalX, double globalY);
    void onPointerButton(std::uint32_t timeMs, std::uint32_t button, bool pressed, double globalX, double globalY);
    void onOutputRemoved(OutputId outputId);
    void onRegistryEffectsChanged();
    void onBeforeDeviceReset();
    void onAfterDeviceReset(bool recovered);
    void releaseOutputMultipass(OutputPointerState& state);
    void damageOutputDeviceRect(OutputId outputId, const QRectF& deviceRectPx);
    void damageAllLiveOutputs();

    static void handlePointerMotion(void* userData, std::uint32_t timeMs, double globalX, double globalY);
    static void handlePointerWarp(void* userData, double globalX, double globalY);
    static void handlePointerButton(void* userData, std::uint32_t timeMs, std::uint32_t button, bool pressed,
                                    double globalX, double globalY);
    static void handleOutputRemoved(void* userData, OutputId outputId);
    static void handlePreFrame(void* userData, std::uint32_t timestampMs);
    static void handlePlanAugment(void* userData, const Compositor& compositor, OutputFramePlan& plan);
    static void handleBeforeDeviceReset(void* userData);
    static void handleAfterDeviceReset(void* userData, bool recovered);

    PhosphorPointerShaders::PointerShaderRegistry m_registry;
    PhosphorShaders::ShaderPresetRegistry m_presetRegistry;
    PhosphorSurfaceShaders::DecorationProfileTree m_decorationTree;
    PerformancePolicy m_policy{};

    QMetaObject::Connection m_effectsChangedConn;
    QMetaObject::Connection m_presetsChangedConn;

    Compositor* m_compositor = nullptr;
    Renderer* m_renderer = nullptr;

    QHash<QString, std::uint64_t> m_packProgramIds;
    ResolvedChain m_cachedChain;
    bool m_chainDirty = true;
    /// UserTextureCache handles of the stage textures, by PackTextureRef::cacheKey. A new chain starts empty.
    QHash<QString, std::uint64_t> m_cachedTextureHandles;
    std::unordered_map<OutputId, OutputPointerState> m_outputStates;

    Qt::MouseButtons m_pressedButtons = Qt::NoButton;
    OutputId m_lastPointerOutput;

    bool m_hasFrameClock = false;
    std::uint32_t m_lastRawFrameMs = 0;
    qint64 m_frameTimeMs = 0;
    std::uint64_t m_lastFrameMonotonicNs = 0;

    bool m_hasInputClock = false;
    std::uint32_t m_lastRawInputMs = 0;
    qint64 m_rawInputUnwrappedMs = 0;
    qint64 m_inputToFrameOffsetMs = 0;
    bool m_hasInputEpochOffset = false;

    std::uint64_t m_preFrameSerial = 0;
    std::uint64_t m_augmentedDrawCount = 0;
    std::uint64_t m_suppressedFrameCount = 0;
};

} // namespace Phosphor
