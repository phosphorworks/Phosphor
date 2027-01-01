// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/ShaderParamBlock.h>
#include <core/FramePlan.h>
#include <core/Handle.h>
#include <gpu/ShaderParamDecode.h>
#include <gpu/AsyncShaderBaker.h>
#include <gpu/SsdChromeCache.h>

#include <PhosphorShaders/ShaderPresetRegistry.h>
#include <PhosphorSurface/DecorationProfile.h>
#include <PhosphorSurface/DecorationProfileTree.h>
#include <PhosphorSurface/SurfaceShaderEffect.h>
#include <PhosphorSurface/SurfaceShaderRegistry.h>
#include <PhosphorSurface/SurfaceThemeResolve.h>

#include <QHash>
#include <QMetaObject>
#include <QString>
#include <QStringList>
#include <QVariantMap>

// QRhi: Qt ships the rhi/ headers only in its private include directory, and no public API covers them.
#include <rhi/qrhi.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Phosphor {

class Compositor;
class Renderer;

struct ContentStretch;

/**
 * @brief Wires all 25 phosphor-shader-packs surface shaders and cached SSD chrome into Compositor and Renderer.
 *
 * Discovers packs through SurfaceShaderRegistry, resolves per-surface chains through DecorationProfileTree and
 * ShaderPresetRegistry, bakes packs off the main thread on Renderer::shaderBaker(), executes single-pass and
 * multipass (including 7-pass Dual Kawase backdrop blur) SurfaceChains via FramePlan offscreen passes, caches
 * all-static composites and leading static prefixes on the GPU, pauses animated iTime when occluded or idle,
 * and supplies frozen decorated padded composites for close ghosts and animations.
 */
class SurfaceDecorationController
{
public:
    struct PerformancePolicy
    {
        bool pauseWhenOccluded = true;
        bool pauseWhenIdle = true;
        bool animateFocusedOnly = false;
        bool suppressWhileFullscreen = false;
        bool reducedMotion = false;
        std::uint64_t idleTimeoutMs = 5000;
        double blurScaleMultiplier = 1.0;

        [[nodiscard]] bool operator==(const PerformancePolicy&) const noexcept = default;
    };

    /// Per-view window-rule decoration overrides (ExcludeDecorations, OverrideDecorationChain,
    /// SetBorder*, SetOpacityTint*).
    struct ViewRuleOverrides
    {
        bool excluded = false;
        bool hasChainOverride = false;
        QStringList chainOverride; ///< Empty when hasChainOverride=true blocks tree-resolved packs
        QHash<QString, QString> chainPresetIds; ///< {packId: presetId}
        QVariantMap chainParams; ///< {packId: {paramId: value}}
        std::optional<bool> borderVisible;
        std::optional<int> borderWidth;
        std::optional<int> borderRadius;
        std::optional<QString> borderColorActive; ///< Hex string or "accent"
        std::optional<QString> borderColorInactive; ///< Hex string or "accent"
        std::optional<bool> opacityTintVisible;
        std::optional<double> tintStrength;
        std::optional<QString> tintColor; ///< Hex string or "accent"

        [[nodiscard]] bool isEmpty() const noexcept
        {
            return !excluded && !hasChainOverride && !borderVisible.has_value() && !borderWidth.has_value()
                && !borderRadius.has_value() && !borderColorActive.has_value() && !borderColorInactive.has_value()
                && !opacityTintVisible.has_value() && !tintStrength.has_value() && !tintColor.has_value();
        }

        [[nodiscard]] bool operator==(const ViewRuleOverrides&) const = default;
    };

    SurfaceDecorationController();
    ~SurfaceDecorationController();

    SurfaceDecorationController(const SurfaceDecorationController&) = delete;
    SurfaceDecorationController& operator=(const SurfaceDecorationController&) = delete;
    SurfaceDecorationController(SurfaceDecorationController&&) = delete;
    SurfaceDecorationController& operator=(SurfaceDecorationController&&) = delete;

    /// Attach to @p compositor and @p renderer, installing pre-frame, augment, capture, and device-reset hooks.
    void attach(Compositor& compositor, Renderer& renderer);
    void detach();

    /// Register surface pack search directories (e.g. bundled phosphor-shader-packs/packs/surface).
    void addPackSearchPath(const QString& path,
                           PhosphorFsLoader::LiveReload liveReload = PhosphorFsLoader::LiveReload::Off);
    void addPackSearchPaths(const QStringList& paths,
                            PhosphorFsLoader::LiveReload liveReload = PhosphorFsLoader::LiveReload::Off);

    [[nodiscard]] PhosphorSurfaceShaders::SurfaceShaderRegistry& registry() noexcept
    {
        return m_registry;
    }
    [[nodiscard]] const PhosphorSurfaceShaders::SurfaceShaderRegistry& registry() const noexcept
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

    [[nodiscard]] const PerformancePolicy& performancePolicy() const noexcept
    {
        return m_policy;
    }
    void setPerformancePolicy(const PerformancePolicy& policy);

    /// Per-view rule decoration overrides (set by PlacementController's appearance RuleEvaluator).
    void setViewRuleOverrides(ViewId viewId, ViewRuleOverrides overrides);
    void clearViewRuleOverrides(ViewId viewId);

    /// Resolve the DecorationProfileTree path for @p viewId (for diagnostics and IPC inspection).
    [[nodiscard]] QString surfacePathForView(const Compositor& compositor, ViewId viewId) const;

    [[nodiscard]] SsdChromeCache& chromeCache() noexcept
    {
        return m_chromeCache;
    }
    [[nodiscard]] const SsdChromeCache& chromeCache() const noexcept
    {
        return m_chromeCache;
    }

    /// Queue asynchronous baking of @p packId on Renderer::shaderBaker(). Returns the program ID (or 0).
    [[nodiscard]] std::uint64_t requestBakePack(const QString& packId);
    /// Queue asynchronous baking of the Tier 1 shared-Dual-Kawase single-pass variant of @p packId.
    [[nodiscard]] std::uint64_t requestBakeSharedBackdropPack(const QString& packId);
    /// Queue asynchronous baking of all discovered surface packs. Returns the number queued.
    [[nodiscard]] int requestBakeAllPacks();

    /// True if @p effect is a glass/blur pack whose buffer passes are all builtin Dual-Kawase passes.
    [[nodiscard]] static bool
    isSharedKawaseBackdropPack(const PhosphorSurfaceShaders::SurfaceShaderEffect& effect) noexcept;
    /// True if @p packId is a non-distorting single-stage pack eligible for Tier 1 main-pass lifting.
    [[nodiscard]] static bool isMainPassLiftablePackId(const QString& packId) noexcept;

    /// How many times the controller resolved a decoration chain from the profile tree, the rules and
    /// the style. A frame with no change resolves none (for tests and diagnostics).
    [[nodiscard]] std::uint64_t chainResolveCount() const noexcept
    {
        return m_chainResolveCount;
    }

    /// How many times the controller translated the friendly parameters of a stage for its shader.
    /// It does so when a chain resolves. A frame with no change translates none (for tests and diagnostics).
    [[nodiscard]] std::uint64_t paramTranslationCount() const noexcept
    {
        return m_paramTranslationCount;
    }

    /// Record user or surface activity at @p nowNs to reset the pause-when-idle timer.
    void notifyActivity(std::uint64_t nowNs) noexcept;

    /// Invalidate all GPU-cached static composites and static prefixes.
    void invalidateChainCaches();

    /// Augment @p framePlan and @p outputPlan with surface decoration chains for all eligible views.
    void augmentFramePlan(const Compositor& compositor, FramePlan& framePlan, OutputFramePlan& outputPlan);

    /// Capture a frozen decorated padded composite of @p viewId into an owned snapshot texture.
    [[nodiscard]] bool captureDecoratedComposite(Compositor& compositor, ViewId viewId, SnapshotCaptureFlags flags,
                                                 SnapshotCaptureResult& outResult);

    /// Translate friendly parameter overrides into the customParams and customColors slots of a stage.
    /// It builds a map and allocates, so call it when a stage resolves, never per frame.
    [[nodiscard]] static ShaderParamBlock translateParams(const PhosphorSurfaceShaders::SurfaceShaderEffect& effect,
                                                          const QVariantMap& friendlyParams);

    /// Diagnostic counters for tests and telemetry.
    [[nodiscard]] std::uint64_t augmentedChainCount() const noexcept
    {
        return m_augmentedChainCount;
    }
    [[nodiscard]] std::uint64_t staticCompositeCacheHits() const noexcept
    {
        return m_staticCompositeCacheHits;
    }
    [[nodiscard]] std::uint64_t staticPrefixCacheHits() const noexcept
    {
        return m_staticPrefixCacheHits;
    }
    [[nodiscard]] std::uint64_t tier0ViewCount() const noexcept
    {
        return m_tier0ViewCount;
    }
    [[nodiscard]] std::uint64_t tier1MainPassViewCount() const noexcept
    {
        return m_tier1MainPassViewCount;
    }
    [[nodiscard]] std::uint64_t tier1SharedBackdropViewCount() const noexcept
    {
        return m_tier1SharedBackdropViewCount;
    }
    [[nodiscard]] std::uint64_t tier2OffscreenViewCount() const noexcept
    {
        return m_tier2OffscreenViewCount;
    }
    [[nodiscard]] ShaderLiftTier lastLiftTierForView(ViewId viewId) const noexcept;
    [[nodiscard]] std::size_t pausedTimeViewCount() const noexcept;
    [[nodiscard]] bool isViewTimePaused(ViewId viewId) const noexcept;
    [[nodiscard]] double viewTimeSeconds(ViewId viewId) const noexcept;

private:
    /// The border of the style, in logical pixels. The pack `border` draws it.
    struct StyleBorder
    {
        int widthSlot = -1; ///< The slot of `borderWidth`. -1 when the stage is another pack
        int radiusSlot = -1;
        std::int32_t outside = 0; ///< The part outside the frame of the window
        std::int32_t over = 0; ///< The part over the window
        std::int32_t radius = 0;

        [[nodiscard]] std::int32_t widthPx(double scale) const noexcept
        {
            const std::int32_t overPx = static_cast<std::int32_t>(std::lround(over * scale));
            return std::max<std::int32_t>(1, bandOutsidePx(outside, scale) + overPx);
        }
        [[nodiscard]] std::int32_t radiusPx(double scale) const noexcept
        {
            return static_cast<std::int32_t>(std::lround(radius * scale));
        }
    };

    struct ResolvedStage
    {
        PhosphorSurfaceShaders::SurfaceShaderEffect effect;
        QVariantMap friendlyParams;
        /// friendlyParams translated for the shader, decoded once when the stage resolves.
        ShaderParamBlock params;
        /// The textures that the pack metadata declares, for uTexture1..3.
        std::array<PackTextureRef, 3> textures;
        std::uint64_t programId = 0;
        std::uint64_t programGeneration = 0;
        std::uint64_t sharedBackdropProgramId = 0;
        std::uint64_t sharedBackdropProgramGeneration = 0;
        double requestedBlurRadiusLogical = 0.0;
        StyleBorder styleBorder;
        bool useSharedBlurredBackdrop = false;
        bool isStaticCacheable = false;
    };

    /// The pixels of a chain on an output. The edges of a window go to the nearest pixel, and the band of the style is
    /// whole pixels beside them.
    struct ChainPixels
    {
        RectI frame;
        RectI canvas;
    };

    struct ResolvedChain
    {
        std::vector<ResolvedStage> stages;
        std::int32_t paddingLogical = 0;
        std::int32_t builtinSsdBorderWidth = 0; ///< The part of the border of the style outside the frame
        bool builtinBorderCoversWindow = false; ///< A rule made the border wider than its place outside the frame
        int leadingStaticCount = 0;
        bool fromBuiltinSsd = false;
        bool anyAnimated = false;
        bool anyNeedsBackdrop = false;
        bool anyAudio = false;
        std::uint64_t programsHash = 0;
    };

    /// The window with its title bar and its border, and what the picture of it covers.
    struct FrameAndCanvas
    {
        RectI frame;
        RectI canvas;
    };
    /// The place of a view without a chain that has more than its main surface: a title bar or subsurfaces. An
    /// animation pack draws one picture, so it needs all of them in it. Nothing for a view with only its main surface.
    [[nodiscard]] std::optional<FrameAndCanvas> plainViewPlace(const Compositor& compositor, ViewId viewId,
                                                               const ContentStretch& stretch) const;

    struct ChainCacheKey
    {
        std::int32_t canvasPxW = 0;
        std::int32_t canvasPxH = 0;
        std::int32_t phaseX = 0; ///< The place of the window inside a pixel, in thousandths
        std::int32_t phaseY = 0;
        std::int32_t canvasPosX = 0;
        std::int32_t canvasPosY = 0;
        std::int32_t frameOffsetX = 0;
        std::int32_t frameOffsetY = 0;
        std::int32_t framePxW = 0;
        std::int32_t framePxH = 0;
        std::int32_t scaleMilli = 1000;
        std::uint64_t contentSerial = 0;
        std::uint64_t titlebarRevision = 0;
        std::uint64_t iconRevision = 0;
        std::uint64_t titlebarTextureId = 0;
        std::uint64_t frameTextureId = 0;
        std::uint64_t configRevision = 0;
        std::uint64_t staticBackdropRevision = 0;
        std::uint64_t programsHash = 0;
        std::uint8_t focusFadeByte = 0;
        std::uint8_t opacityByte = 255;
        bool isMaximized = false;
        bool isTiled = false;
        bool isUrgent = false;
        int prefixCount = 0;
        /// What the pixels are when they hold colors that sRGB cannot. Nothing stands for sRGB.
        std::optional<ColorImageDescription> colors;

        [[nodiscard]] bool operator==(const ChainCacheKey&) const noexcept = default;
    };

    struct ChainCacheMapKey
    {
        ViewId viewId;
        OutputId outputId;

        [[nodiscard]] bool operator==(const ChainCacheMapKey&) const noexcept = default;
    };

    struct ChainCacheMapKeyHash
    {
        [[nodiscard]] std::size_t operator()(const ChainCacheMapKey& k) const noexcept
        {
            const std::uint64_t a = static_cast<std::uint64_t>(k.viewId.raw);
            const std::uint64_t b = static_cast<std::uint64_t>(k.outputId.raw);
            return static_cast<std::size_t>((a * 0x9e3779b97f4a7c15ULL) ^ (b + 0xbf58476d1ce4e5b9ULL));
        }
    };

    struct CachedChainEntry
    {
        std::unique_ptr<QRhiTexture> texture;
        std::uint64_t externalId = 0;
        ChainCacheKey key{};
        std::uint64_t expectedCopySerialAfter = 0;
        bool valid = false;
    };

    struct ViewAnimClock
    {
        double accumSec = 0.0;
        std::uint64_t lastTickNs = 0;
        float lastDeltaSec = 0.0f;
        std::int32_t frameCount = 0;
        bool paused = false;
        bool initialized = false;
    };

    [[nodiscard]] ShaderProgramSpec buildProgramSpec(const PhosphorSurfaceShaders::SurfaceShaderEffect& effect) const;
    [[nodiscard]] ShaderProgramSpec
    buildSharedBackdropProgramSpec(const PhosphorSurfaceShaders::SurfaceShaderEffect& effect) const;
    [[nodiscard]] bool canLiftDirectSurface(const Compositor& compositor, ViewId viewId) const noexcept;
    /// Every input of resolveViewChainUncached() that can change. The cached chain of a view is valid
    /// while this key is the same.
    struct ChainInputsKey
    {
        std::uint64_t configRevision = 0; ///< Profile tree, presets, pack registry, rules, policy
        std::uint64_t bakerRevision = 0; ///< Bake state and generation of every shader program
        std::uint64_t themeRevision = 0; ///< DecorationStyle and DecorationPalette of the compositor
        std::uint32_t viewBits = 0; ///< The state of the view that the chain reads (ChainViewBit)

        [[nodiscard]] bool operator==(const ChainInputsKey&) const noexcept = default;
    };
    struct ResolvedChainCacheEntry
    {
        ChainInputsKey inputs;
        ResolvedChain chain;
        bool resolved = false; ///< resolveViewChainUncached() returned true
    };

    [[nodiscard]] ChainInputsKey buildChainInputsKey(const Compositor& compositor, ViewId viewId) const noexcept;
    /// The decoration chain of @p viewId, or nullptr when the view has none. It resolves the chain
    /// again only when an input changed. The pointer is valid until the next call for the same view,
    /// or until the cache is cleared.
    [[nodiscard]] const ResolvedChain* cachedViewChain(const Compositor& compositor, ViewId viewId);
    /// Whether @p viewId is tiled, from the column that preFrameSync() fills once for each tick.
    [[nodiscard]] bool viewTiled(const Compositor& compositor, ViewId viewId) const noexcept;
    /// Give the views the border sizes of their rules. Only the border of the style takes them here: a chain with a
    /// pack of its own draws its own border.
    void syncBorderRules();
    [[nodiscard]] bool resolveViewChainUncached(const Compositor& compositor, ViewId viewId, ResolvedChain& outChain);
    /// The window with its title bar. With @p stretch, as the picture for a pack shows it.
    [[nodiscard]] RectI viewFrameLogical(const Compositor& compositor, ViewId viewId,
                                         const ContentStretch* stretch = nullptr) const noexcept;
    [[nodiscard]] std::uint64_t computeViewContentFingerprint(const Compositor& compositor,
                                                              ViewId viewId) const noexcept;
    void bindPackUserTextures(const ResolvedStage& stage, CustomShaderDrawData& outData);
    void populateStageCustomDraw(const Compositor& compositor, ViewId viewId, const ResolvedStage& stage,
                                 std::size_t stageIndex, const RectI& canvasPx, const RectI& framePx,
                                 const OutputFramePlan& outputPlan, double timeSec, float timeDeltaSec,
                                 std::int32_t frameNum, CustomShaderDrawData& outData);
    [[nodiscard]] ChainCacheKey buildChainCacheKey(const Compositor& compositor, ViewId viewId,
                                                   const ResolvedChain& chain, const RectI& canvasPx,
                                                   const RectI& framePx, const RectI& outputLogical, double effScale,
                                                   std::uint64_t staticBackdropRev) const noexcept;
    /// @p colors is ChainCacheKey::colors.
    [[nodiscard]] bool ensureChainCacheTexture(CachedChainEntry& entry, const QSize& pixelSize,
                                               const std::optional<ColorImageDescription>& colors);
    /// Draws the chain of a view into a texture of its own, and returns null on a failure. @p wideColors asks for the
    /// colors of that HDR output in place of sRGB.
    [[nodiscard]] std::unique_ptr<QRhiTexture>
    renderDecoratedView(Compositor& compositor, ViewId viewId, const ResolvedChain& chain,
                        const OutputFramePlan& outputPlan, const RectI& outputLogical, const RectI& canvasPx,
                        const RectI& framePx, OutputId wideColors, const ContentStretch& stretch);
    /// Compositor::hasWideStaticBackdrop(), which each revision of the backdrop asks once.
    [[nodiscard]] bool hasWideStaticBackdrop(const Compositor& compositor, OutputId outputId);
    void releaseChainCacheEntry(CachedChainEntry& entry, bool deferDestroy);
    void releaseChainCacheForViewOutput(ViewId viewId, OutputId outputId, bool deferDestroy);
    void releaseAllChainCaches(bool deferDestroy);
    /// The width of the part of the band outside the window. A band of the style is at least one pixel wide.
    [[nodiscard]] static std::int32_t bandOutsidePx(std::int32_t widthLogical, double scale) noexcept;
    [[nodiscard]] static bool isOpaqueBorderStage(const ResolvedStage& stage);
    /// How far the window goes below an opaque band of the style in a corner. The window and the band end on the same
    /// curve there, and both have a soft edge, so the wallpaper would show through the two edges.
    [[nodiscard]] static std::int32_t windowBelowBandPx(const ResolvedChain& chain, double scale);
    /// Makes the corners of the window draw @p item smaller by @p belowBandPx. @p framePx includes the band.
    static void putCornersBelowBand(QuadDrawItem& item, const ResolvedChain& chain, const RectI& framePx,
                                    std::int32_t belowBandPx, double scale);
    [[nodiscard]] static ChainPixels chainPixels(const ResolvedChain& chain, const RectI& baseFrameLogical,
                                                 const RectI& canvasLogical, const RectI& outputLogical,
                                                 double scale) noexcept;
    [[nodiscard]] static RectI expandBuiltInSsdFrame(const RectI& baseFrameLogical,
                                                     const ResolvedChain& chain) noexcept;
    void onRegistryEffectsChanged();
    void onPresetsChanged();
    void preFrameSync(std::uint32_t timestampMs);
    void onBeforeDeviceReset();
    void onAfterDeviceReset(bool recovered);
    void tickViewClock(ViewId viewId, std::uint64_t nowNs, bool shouldPause, double& outTimeSec, float& outDeltaSec,
                       std::int32_t& outFrameNum);

    static void handlePreFrame(void* userData, std::uint32_t timestampMs);
    static void handleSurfaceAugment(void* userData, const Compositor& compositor, FramePlan& framePlan,
                                     OutputFramePlan& outputPlan);
    static bool handleSurfaceCapture(void* userData, Compositor& compositor, ViewId viewId, SnapshotCaptureFlags flags,
                                     SnapshotCaptureResult* outResult);
    static void handleBeforeDeviceReset(void* userData);
    static void handleAfterDeviceReset(void* userData, bool recovered);

    PhosphorSurfaceShaders::SurfaceShaderRegistry m_registry;
    PhosphorShaders::ShaderPresetRegistry m_presetRegistry;
    PhosphorSurfaceShaders::DecorationProfileTree m_decorationTree;
    PerformancePolicy m_policy{};
    SsdChromeCache m_chromeCache;

    QMetaObject::Connection m_effectsChangedConn;
    QMetaObject::Connection m_presetsChangedConn;
    Compositor* m_compositor = nullptr;
    Renderer* m_renderer = nullptr;
    std::uint64_t m_passStageId = 0;

    QHash<QString, std::uint64_t> m_packProgramIds;
    QHash<QString, std::uint64_t> m_sharedBackdropProgramIds;
    QHash<QString, std::uint64_t> m_cachedTextureHandles;
    std::unordered_map<ChainCacheMapKey, CachedChainEntry, ChainCacheMapKeyHash> m_chainCaches;
    struct WideBackdrop
    {
        std::uint64_t revision = 0; ///< Compositor::staticBackdropRevision(), which starts at 1
        bool isWide = false;
    };
    std::unordered_map<OutputId, WideBackdrop> m_wideBackdrops;
    const ResolvedChain m_noChain; ///< For the picture of a view without packs
    std::unordered_map<ViewId, RectI> m_lastPaddedCanvasByView;
    std::unordered_set<OutputId> m_outputsWithMovedChain; ///< The last frame had a decoration away from its rest
    std::unordered_map<ViewId, ViewAnimClock> m_viewClocks;
    std::unordered_map<ViewId, std::uint64_t> m_lastSeenContentSerials;
    std::unordered_map<ViewId, ViewRuleOverrides> m_viewRuleOverrides;
    std::unordered_map<ViewId, ShaderLiftTier> m_lastViewLiftTier;
    std::unordered_map<ViewId, ResolvedChainCacheEntry> m_resolvedChains;
    std::uint64_t m_chainResolveCount = 0;
    std::uint64_t m_paramTranslationCount = 0;
    std::unordered_map<ViewId, bool> m_tickTiled; ///< Compositor::isViewTiled() of each mapped view, per tick

    double m_lastPointerX = 0.0;
    double m_lastPointerY = 0.0;
    ViewId m_lastActiveView{};
    std::uint64_t m_lastActivityNs = 0;
    std::uint64_t m_frameNs = 0; ///< The time of the frame, the same in each plan and on each output
    std::uint64_t m_configRevision = 1;
    std::uint64_t m_augmentedChainCount = 0;
    std::uint64_t m_staticCompositeCacheHits = 0;
    std::uint64_t m_staticPrefixCacheHits = 0;
    std::uint64_t m_tier0ViewCount = 0;
    std::uint64_t m_tier1MainPassViewCount = 0;
    std::uint64_t m_tier1SharedBackdropViewCount = 0;
    std::uint64_t m_tier2OffscreenViewCount = 0;
    bool m_inCapture = false;
};

} // namespace Phosphor
