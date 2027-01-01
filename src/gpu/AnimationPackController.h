// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/ShaderParamBlock.h>
#include <core/Effects.h>
#include <core/FramePlan.h>
#include <core/Handle.h>
#include <gpu/ShaderParamDecode.h>
#include <gpu/AsyncShaderBaker.h>

#include <PhosphorAnimation/AnimationShaderEffect.h>
#include <PhosphorAnimation/AnimationShaderRegistry.h>

#include <QHash>
#include <QMetaObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVariantMap>

#include <cstdint>
#include <optional>
#include <unordered_map>

namespace Phosphor {

class Compositor;
class MotionRuntime;
class Renderer;
enum class PackDraw : std::uint8_t;

/**
 * @brief Wires all 94 phosphor-shader-packs animation packs into Compositor and Renderer.
 *
 * Discovers packs through AnimationShaderRegistry and bakes them asynchronously on Renderer::shaderBaker().
 * Caches pack textures in Renderer::userTextureCache() and augments OutputFramePlan draws for active animations.
 */
class AnimationPackController
{
public:
    AnimationPackController();
    ~AnimationPackController();

    AnimationPackController(const AnimationPackController&) = delete;
    AnimationPackController& operator=(const AnimationPackController&) = delete;
    AnimationPackController(AnimationPackController&&) = delete;
    AnimationPackController& operator=(AnimationPackController&&) = delete;

    /// Attach to @p compositor, @p renderer, and @p motion, installing the plan-augment callback.
    void attach(Compositor& compositor, Renderer& renderer, MotionRuntime& motion);
    void detach();

    /// Register animation pack search directories (e.g. bundled phosphor-shader-packs/packs/animation).
    void addPackSearchPath(const QString& path,
                           PhosphorFsLoader::LiveReload liveReload = PhosphorFsLoader::LiveReload::Off);
    void addPackSearchPaths(const QStringList& paths,
                            PhosphorFsLoader::LiveReload liveReload = PhosphorFsLoader::LiveReload::Off);

    [[nodiscard]] PhosphorAnimationShaders::AnimationShaderRegistry& registry() noexcept
    {
        return m_registry;
    }
    [[nodiscard]] const PhosphorAnimationShaders::AnimationShaderRegistry& registry() const noexcept
    {
        return m_registry;
    }
    [[nodiscard]] QStringList availablePackIds() const;

    /// Queue asynchronous baking of @p packId on Renderer::shaderBaker(). Returns the program ID (or 0).
    [[nodiscard]] std::uint64_t requestBakePack(const QString& packId);
    /// Queue asynchronous baking of all discovered animation packs. Returns the number queued.
    [[nodiscard]] int requestBakeAllPacks();

    /// Per-event shader rule override (OverrideAnimationShader).
    struct ViewShaderOverride
    {
        QString effectId;
        QString presetId;
        QVariantMap params;
        bool explicitlyCleared = false; ///< True when rule sets empty effectId ("no shader" sentinel)

        [[nodiscard]] bool operator==(const ViewShaderOverride&) const = default;
    };

    /// Per-view rule overrides applied during animation pack resolution.
    struct ViewRuleOverrides
    {
        bool excluded = false;
        QHash<QString, ViewShaderOverride> eventOverrides;

        [[nodiscard]] bool operator==(const ViewRuleOverrides&) const = default;
    };

    void setViewRuleOverrides(ViewId viewId, ViewRuleOverrides overrides);
    void clearViewRuleOverrides(ViewId viewId);

    /// The packs that the window rules name. They are baked now, so the first window that a rule matches opens with
    /// its pack.
    void setRulePacks(QSet<QString> packIds);

    /// Update Compositor's focus and held-move tracking flags from MotionRuntime's ShaderProfileTree, and bake the
    /// packs that it names. Call it after each change of that tree.
    void syncCompositorFlags();

    /// Augment @p plan with custom shader draws for any active animations whose packs are ready.
    void augmentOutputPlan(const Compositor& compositor, FramePlan& framePlan, OutputFramePlan& plan);

    /// How many times the controller translated the friendly parameters of a pack for its shader. The
    /// frames of one running animation translate once (for tests and diagnostics).
    [[nodiscard]] std::uint64_t paramTranslationCount() const noexcept
    {
        return m_paramTranslationCount;
    }

    /// Total custom shader draws emitted across augmented frame plans (for diagnostics and tests).
    [[nodiscard]] std::uint64_t augmentedDrawCount() const noexcept
    {
        return m_augmentedDrawCount;
    }

    /// Translate friendly parameter overrides into the customParams and customColors slots of a pack.
    /// It builds a map and allocates. The frame path takes its blocks from a cache (cachedParams).
    [[nodiscard]] static ShaderParamBlock translateParams(const PhosphorAnimationShaders::AnimationShaderEffect& effect,
                                                          const QVariantMap& friendlyParams);

    /// True if @p effect's appliesTo metadata allows it on @p eventClass
    /// ("appearance", "geometry", "move", "desktop", "strip", "tab").
    [[nodiscard]] static bool effectAppliesToClass(const PhosphorAnimationShaders::AnimationShaderEffect& effect,
                                                   QLatin1StringView eventClass);

    /// Classify an animation pack into its three-tier execution tier (workspace#116).
    [[nodiscard]] static ShaderLiftTier
    classifyAnimationLiftTier(const PhosphorAnimationShaders::AnimationShaderEffect& effect) noexcept;

    /// Default animation pack ID used for WindowOpen and WindowClose when not overridden or under reduced motion.
    [[nodiscard]] static QString defaultOpenClosePackId()
    {
        return QStringLiteral("fade");
    }

private:
    struct ResolvedPack
    {
        PhosphorAnimationShaders::AnimationShaderEffect effect;
        QVariantMap friendlyParams;
        /// friendlyParams translated for the shader, decoded when the pack resolves.
        ShaderParamBlock params;
        std::uint64_t programId = 0;
        std::uint64_t programGeneration = 0;
    };

    [[nodiscard]] ShaderProgramSpec
    buildProgramSpec(const PhosphorAnimationShaders::AnimationShaderEffect& effect) const;
    /// The pack that the profile tree or a window rule gives an event.
    struct PackChoice
    {
        QString effectId;
        QString presetId;
        QVariantMap parameters;
    };
    /// Empty when the event has no pack, or one that is not for @p eventClass.
    [[nodiscard]] std::optional<PackChoice> choosePack(const QString& eventPath, QLatin1StringView eventClass,
                                                       const QString& defaultPackId, ViewId viewId, bool isGhost) const;
    /// Bakes each pack that the profile tree and the window rules name, so the first animation already has its pack.
    void bakeChosenPacks();
    void updateTrackingFlags();
    [[nodiscard]] bool resolveReadyPack(const QString& eventPath, QLatin1StringView eventClass,
                                        const QString& defaultPackId, ResolvedPack& outPack, ViewId viewId = {},
                                        bool isGhost = false);
    /// The animation of a live window that a ready pack draws.
    enum class LiveLeg : std::uint8_t {
        None,
        HeldMove,
        TabSwitch,
        Morph,
        Transform,
    };
    [[nodiscard]] LiveLeg resolveLiveLeg(const Compositor& compositor, ViewId viewId, ResolvedPack& outPack);
    /// See Renderer::packDrawsView().
    [[nodiscard]] PackDraw drawsView(const Compositor& compositor, OutputId output, ViewId viewId);
    static PackDraw handlePackDrawsView(void* userData, const Compositor& compositor, OutputId output, ViewId viewId);
    static bool handlePackDrawsMorph(void* userData, const Compositor& compositor, ViewId viewId,
                                     LayoutCrossfadeKind kind);
    static bool handlePackDrawsTabSwitch(void* userData, const Compositor& compositor, ViewId viewId);
    void seedAnimationPresets();
    void pruneClosingRuleOverrides(const Compositor& compositor);
    void bindPackUserTextures(const PhosphorAnimationShaders::AnimationShaderEffect& effect,
                              CustomShaderDrawData& outData, int maxSlots = 3);
    void onRegistryEffectsChanged();

    void augmentDesktopSwitchPass(const Compositor& compositor, OutputFramePlan& plan);
    void augmentDesktopPeekPass(const Compositor& compositor, OutputFramePlan& plan);
    void augmentStripScrollPass(const Compositor& compositor, FramePlan& framePlan, OutputFramePlan& plan);
    void augmentWindowAndGhostDraws(const Compositor& compositor, OutputFramePlan& plan);

    static void handleFramePlanStage(void* userData, const Compositor& compositor, FramePlan& framePlan,
                                     OutputFramePlan& plan);

    PhosphorAnimationShaders::AnimationShaderRegistry m_registry;
    QMetaObject::Connection m_effectsChangedConn;
    Compositor* m_compositor = nullptr;
    Renderer* m_renderer = nullptr;
    MotionRuntime* m_motion = nullptr;
    std::uint64_t m_passStageId = 0;
    QHash<QString, std::uint64_t> m_packProgramIds;
    QHash<QString, std::uint64_t> m_cachedTextureHandles;
    QSet<std::uint32_t> m_outputsWithSurfaceExtentDraw;
    QSet<QString> m_rulePacks;
    std::unordered_map<ViewId, ViewRuleOverrides> m_viewRuleOverrides;
    std::unordered_map<ViewId, ViewRuleOverrides> m_closingRuleOverrides;
    std::uint64_t m_augmentedDrawCount = 0;

    /// One translated parameter set. The pack of an animated draw resolves again in each frame, with
    /// the same effect, parameters and program, so a few entries serve every running animation.
    struct ParamCacheEntry
    {
        QString effectId;
        QVariantMap friendlyParams;
        std::uint64_t generation = 0;
        ShaderParamBlock block;
    };
    static constexpr std::size_t kParamCacheCapacity = 16;
    [[nodiscard]] ShaderParamBlock cachedParams(const PhosphorAnimationShaders::AnimationShaderEffect& effect,
                                                const QVariantMap& friendlyParams, std::uint64_t generation);
    std::vector<ParamCacheEntry> m_paramCache;
    std::size_t m_paramCacheNext = 0;
    std::uint64_t m_paramTranslationCount = 0;
};

} // namespace Phosphor
