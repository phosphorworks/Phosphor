// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Compositor.h>
#include <gpu/AnimationPackController.h>
#include <gpu/MotionRuntime.h>
#include <gpu/PointerTrailController.h>
#include <gpu/SurfaceDecorationController.h>
#include <placement/PhosphorApps.h>
#include <placement/PhosphorHost.h>

#include <PhosphorAnimation/QtQuickClockManager.h>
#include <PhosphorCompositor/DecorationManager.h>
#include <PhosphorCompositor/PlacementDragTracker.h>
#include <PhosphorCompositor/PlacementScreenChangeHandler.h>
#include <PhosphorCompositor/PlacementSnapAssistHandler.h>
#include <PhosphorCompositor/PlacementSnapHandler.h>
#include <PhosphorCompositor/PlacementTilingHandler.h>
#include <PhosphorEngine/IPlacementModePlugin.h>
#include <PhosphorEngine/InteractiveResize.h>
#include <PhosphorEngine/TouchpadGestures.h>
#include <PhosphorEngineRuntime/EnginePlacementTransport.h>
#include <PhosphorEngineRuntime/EngineRuntime.h>
#include <PhosphorEngineRuntime/LayoutService.h>
#include <PhosphorPlacementIpc/PlacementIpcHost.h>
#include <PhosphorRules/RuleEvaluator.h>
#include <PhosphorRules/RuleSet.h>

#include <QHash>
#include <QObject>
#include <QRect>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVector>

#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Phosphor {

class GpuDevice;
class InProcessOverlayManager;
class OverviewView;
class PhosphorPhysicalScreenSource;
class PhosphorPanelSource;
class PhosphorVirtualDesktopBackend;
class SwitcherView;
class Renderer;

/// Placement-engine host capabilities advertised by Phosphor.
[[nodiscard]] QStringList defaultPlacementHostCapabilities();

/// Resolve the app-private placement-engine plugin directory.
/// Search order: installed relative dir, build tree `../plugins/placement-engine`,
/// build tree `plugins/placement-engine`, compiled install prefix fallback.
[[nodiscard]] QString resolvePlacementPluginDir(const QString& applicationDir = {},
                                                const QString& relativeInstalledDir = {},
                                                const QString& fallbackInstalledDir = {});

/// Configuration for embedding EngineRuntime inside Phosphor.
struct PlacementControllerOptions
{
    /// App directory name passed to PhosphorPaths::setAppDirectoryName when non-empty.
    QString appDirectoryName = QStringLiteral("phosphor");

    /// Capabilities advertised by this host to placement mode plugins and IPC.
    QStringList hostCapabilities = defaultPlacementHostCapabilities();
    /// Optional explicit placement-engine plugin search directories, highest priority first.
    QStringList pluginSearchDirs = {};
    /// Optional app-private placement-engine plugin directory. Empty uses resolvePlacementPluginDir().
    QString appPrivatePluginDir = {};
    /// Discover and load placement mode .so plugins via PlacementModePluginLoader.
    bool discoverModePlugins = true;
    /// Optional explicit placement mode plugin override (for tests).
    std::optional<QList<std::shared_ptr<PhosphorEngine::IPlacementModePlugin>>> modePlugins = std::nullopt;

    /// Optional shared GPU device and compositor renderer for in-process
    /// QQuickRenderControl overlays (workspace#6 Phase 7c). When both are set
    /// and enableInProcessOverlays is true, EngineRuntime overlays render
    /// directly as compositor scene nodes on the shared QRhi.
    GpuDevice* gpuDevice = nullptr;
    Renderer* renderer = nullptr;
    bool enableInProcessOverlays = true;

    /// Instantiate and attach MotionRuntime, AnimationPackController,
    /// SurfaceDecorationController, and PointerTrailController when renderer is non-null,
    /// and sync live Facet settings from EngineRuntime into them.
    bool enableEffectsRuntime = true;

    /// Scan QStandardPaths::GenericDataLocation for bundled and user shader packs and curves.
    /// Set false in tests to load only the explicit extra*Paths directories without touching XDG_DATA_DIRS.
    bool discoverSystemEffectPacks = true;

    /// Optional extra shader-pack and curve directories (appended at highest priority).
    QStringList extraAnimationPackPaths;
    QStringList extraSurfacePackPaths;
    QStringList extraPointerPackPaths;
    QStringList extraCurvePaths;

    /// Builds the environment for host applications that EngineRuntime launches (such as Mullion and Facet).
    PhosphorApps::EnvironmentProvider childProcessEnvironment = {};
    /// Optional override for launching host applications (for tests).
    PhosphorApps::ProcessLauncher editorLauncher = {};
    /// Optional override for locating the layout editor executable (for tests).
    PhosphorApps::ExecutableResolver editorExecutableResolver = {};
    /// Optional override for locating the settings executable (for tests).
    PhosphorApps::ExecutableResolver settingsExecutableResolver = {};
    /// Optional override for creating an XDG activation token when launching settings (for tests).
    PhosphorApps::ActivationTokenProvider activationTokenProvider = {};
    /// Optional override for revoking an XDG activation token when launching settings fails (for tests).
    PhosphorApps::ActivationTokenRevoker activationTokenRevoker = {};
};

/// "appId|stableId" (or the stable id alone when there is no app id), built once for a pair of ids.
/// The cache holds the two ids that it was built from and compares them at each call, so no caller
/// has to tell it that an id changed. A call with the same ids allocates nothing.
struct CompositeIdCache
{
    QString stableId;
    QString appId;
    QString composite;
    bool valid = false;

    [[nodiscard]] const QString& get(const QString& stable, const QString& app);
};

class CompositorWorkspaceHost;
class ShellCheatsheet;
class ShellMessage;

/// What a command set for one window. A property without a value comes from the window rules.
struct WindowProperties
{
    std::optional<bool> keepAbove;
    std::optional<bool> keepBelow;
    std::optional<bool> noBorder;
    std::optional<float> opacity; ///< From 0 to 1
    std::optional<float> scrollFactor; ///< From Compositor::kMinViewScrollFactor to kMaxViewScrollFactor

    [[nodiscard]] bool operator==(const WindowProperties&) const noexcept = default;
};

/**
 * @brief In-process placement composition root for Phosphor (workspace#6 Phase 6).
 *
 * Owns PhosphorHost (IHost), EngineRuntime (with native screen, workspace, and
 * shortcut backends), EnginePlacementTransport (zero-D-Bus-hop compositor
 * transport), PlacementDragTracker, and PlacementIpcHost.
 *
 * Routes multi-window layout batches and live interactive resize proposals
 * (workspace#39) into Compositor::beginLayoutTransaction() so every affected
 * window updates atomically in one frame.
 */
class PlacementController final : public QObject,
                                  public PhosphorCompositor::IPlacementDragObserver,
                                  public PhosphorCompositor::IPlacementScreenChangeObserver
{
    Q_OBJECT

public:
    explicit PlacementController(Compositor* compositor, PlacementControllerOptions options = {},
                                 QObject* parent = nullptr);
    ~PlacementController() override;

    PlacementController(const PlacementController&) = delete;
    PlacementController& operator=(const PlacementController&) = delete;

    [[nodiscard]] bool start();
    void stop();

    [[nodiscard]] bool isRunning() const noexcept
    {
        return m_running;
    }

    [[nodiscard]] Compositor* compositor() const noexcept
    {
        return m_compositor;
    }

    [[nodiscard]] PhosphorHost* host() noexcept
    {
        return &m_host;
    }

    /// Whether the engine reads its files again when another program changes them: its settings, rules, layouts and
    /// templates. When this goes on again, the engine reads what changed meanwhile. It is on by default.
    void setEngineFileReloadEnabled(bool enabled);
    /// Whether engineFileMistake() waits, for example while the session is locked. After that, it comes only for a
    /// mistake that is still in the file.
    void setEngineFileMessagesHeld(bool held);

    [[nodiscard]] PhosphorEngineRuntime::EngineRuntime* runtime() const noexcept
    {
        return m_runtime.get();
    }

    [[nodiscard]] PhosphorEngineRuntime::EnginePlacementTransport* transport() const noexcept
    {
        return m_transport.get();
    }

    [[nodiscard]] PhosphorCompositor::PlacementDragTracker* dragTracker() const noexcept
    {
        return m_dragTracker.get();
    }

    [[nodiscard]] PhosphorCompositor::DecorationManager* decorationManager() const noexcept
    {
        return m_decorationManager.get();
    }

    [[nodiscard]] PhosphorCompositor::PlacementSnapAssistHandler* snapAssistHandler() const noexcept
    {
        return m_snapAssistHandler.get();
    }

    [[nodiscard]] PhosphorCompositor::PlacementSnapHandler* snapHandler() const noexcept
    {
        return m_snapHandler.get();
    }

    [[nodiscard]] PhosphorCompositor::PlacementScreenChangeHandler* screenChangeHandler() const noexcept
    {
        return m_screenChangeHandler.get();
    }

    [[nodiscard]] PhosphorCompositor::PlacementTilingHandler* tilingHandler() const noexcept
    {
        return m_tilingHandler.get();
    }

    /// The IPC targets of the placement engine, while it runs. The program puts them on its routers. They follow the
    /// lock state of the compositor.
    [[nodiscard]] PhosphorPlacementIpc::PlacementIpcHost* ipcHost() const noexcept
    {
        return m_ipcHost.get();
    }

    [[nodiscard]] InProcessOverlayManager* overlayManager() const noexcept
    {
        return m_overlayManager.get();
    }

    [[nodiscard]] SwitcherView* switcherView() const noexcept
    {
        return m_switcherView.get();
    }

    [[nodiscard]] OverviewView* overviewView() const noexcept
    {
        return m_overviewView.get();
    }

    [[nodiscard]] MotionRuntime* motionRuntime() const noexcept
    {
        return m_motionRuntime.get();
    }

    [[nodiscard]] AnimationPackController* animationPackController() const noexcept
    {
        return m_animationController.get();
    }

    [[nodiscard]] SurfaceDecorationController* surfaceDecorationController() const noexcept
    {
        return m_surfaceController.get();
    }

    [[nodiscard]] PointerTrailController* pointerTrailController() const noexcept
    {
        return m_pointerController.get();
    }

    [[nodiscard]] int loadedRuleCount() const noexcept
    {
        return m_ruleSet.count();
    }

    /// Return true when tiling or scrolling placement manages @p id instead of floating clamping.
    [[nodiscard]] bool isViewManagedByPlacement(ViewId id) const;
    /// Where the engines have a window or its tab group.
    struct EnginePlace
    {
        QString screenId; ///< The screen, or the part of a split screen
        WorkspaceLayoutMode mode = WorkspaceLayoutMode::Default; ///< The mode that places the windows there
        bool isHeld = false; ///< The engine of that mode has a tile, a column or a zone for the window
        [[nodiscard]] bool isTiling() const noexcept
        {
            return mode == WorkspaceLayoutMode::Scroll || mode == WorkspaceLayoutMode::Autotile
                || mode == WorkspaceLayoutMode::Luau;
        }
    };
    /// The one answer to the screen, the mode and the tile of @p id, from the engines. A window that no engine has is
    /// on the screen where it, or the tab that shows for it, is. With @p on, the answer is for the time when that
    /// workspace of its output shows. A window on all workspaces can have another place there.
    [[nodiscard]] EnginePlace enginePlaceFor(ViewId id, WorkspaceId on = {}) const;
    /// The area of the screen that has the column of @p id, when the strip crops its columns at the screen edge.
    [[nodiscard]] RectI cropFor(ViewId id) const;
    struct StripCrop
    {
        RectI area;
        OutputId output; ///< The output of the strip
    };
    /// The areas of the screens with such a strip. Empty when no column can be over another screen.
    [[nodiscard]] const QHash<QString, StripCrop>& stripCrops() const;

    /// The layout decides the place of @p id, also when it is a tile that is minimized now.
    [[nodiscard]] bool isPlacedByLayout(ViewId id) const;

    /// The properties of @p id that win over the window rules, until the window closes.
    [[nodiscard]] WindowProperties windowProperties(ViewId id) const;
    /// Replaces them and applies the rules again. False: the window has no content yet, or no rule may change it.
    [[nodiscard]] bool setWindowProperties(ViewId id, const WindowProperties& properties);

    /// Sets the floating state of @p id through the engine and compositor while preserving any pending output move.
    [[nodiscard]] bool setWindowFloating(ViewId id, bool floating);

    /// Reload window rules from EngineRuntime::ruleService() and re-evaluate every live view.
    void reloadWindowRules();

    /// The layout mode that places the windows of @p workspace. A workspace with no mode of its own answers with
    /// the mode of its output, and Default means that nothing places its windows.
    [[nodiscard]] WorkspaceLayoutMode runningLayoutMode(WorkspaceId workspace) const;
    /// The mode that places the windows of @p workspace on @p output.
    [[nodiscard]] WorkspaceLayoutMode runningLayoutMode(WorkspaceId workspace, OutputId output) const;
    /// The mode that places the windows of @p workspace on the screen or the part of a screen @p screenId.
    [[nodiscard]] WorkspaceLayoutMode runningLayoutMode(WorkspaceId workspace, const QString& screenId) const;
    /// The mode that the touchpad gestures act on, for the workspace that @p screenId shows.
    [[nodiscard]] PhosphorEngine::TouchpadGestures::PlacementMode placementModeForScreen(const QString& screenId) const;
    /// Return true when @p id, or the first tab of its group, has a zone and snapping runs there. The engine keeps the
    /// zone of a window that floats and while snapping is off, but then the zone does not place the window.
    [[nodiscard]] bool isPlacedByZone(ViewId id) const;
    /// Whether the user has placement settings for the place of @p workspace in the row, for example a layout. The
    /// mode that the workspace itself has does not count.
    [[nodiscard]] bool hasWorkspaceSettings(WorkspaceId workspace) const;
    /// Canonical mode IDs of enabled loaded modes, then "off".
    [[nodiscard]] QStringList availableLayoutModes() const;
    /// Loaded placement mode descriptors for the overview in registry order:
    /// [{id, name, icon, enabled, overviewActions: [{id, icon, label}]}].
    [[nodiscard]] QVariantList overviewModes() const;
    /// Whether @p modeId is currently loaded in PlacementModeRegistry.
    [[nodiscard]] bool hasLoadedMode(const QString& modeId) const;
    /// Canonical modeId running for @p workspace on its primary output, or empty when off/modeless.
    [[nodiscard]] QString runningModeId(WorkspaceId workspace) const;
    /// Canonical modeId running for @p workspace on @p output, or empty when off/modeless.
    [[nodiscard]] QString runningModeId(WorkspaceId workspace, OutputId output) const;
    /// Canonical modeId running for @p workspace on @p screenId (output or split part), or empty when off/modeless.
    [[nodiscard]] QString runningModeId(WorkspaceId workspace, const QString& screenId) const;
    using LayoutModeFault = PhosphorEngineRuntime::LayoutService::ModeChoiceFault;
    /// Gives @p workspace the mode that the user picks, also when it has that mode and the settings turned it off.
    /// False when the engine cannot save it, and then the workspace keeps its old mode.
    bool chooseWorkspaceLayoutMode(WorkspaceId workspace, WorkspaceLayoutMode mode);
    /// Applies a canonical loaded @p modeId (including non-built-in plugin modes) across all enabled outputs of
    /// @p workspace in one batch. Returns the fault when the mode cannot be applied or saved.
    std::expected<void, LayoutModeFault> chooseWorkspaceModeId(WorkspaceId workspace, const QString& modeId);

    /// The engine screens of the parts of @p output, or none when the user did not split it.
    [[nodiscard]] QStringList partsOf(OutputId output) const;
    /// The strip of a screen of the engine: a whole output or a part of it.
    [[nodiscard]] static StripId stripOf(OutputId output, const QString& screenId);
    /// Stops the strips of an output that gets other parts or shows another workspace.
    void forgetStrips(OutputId output);
    /// Stops each strip of @p output whose part has another area than at the start of the movement.
    void forgetStripsOfMovedParts(OutputId output);
    /// The area of a part of an output. Empty for a whole output.
    [[nodiscard]] RectI partArea(const QString& screenId) const;
    /// The name that the engines use for the screen of the window @p id, which is a part when its output is split.
    [[nodiscard]] QString engineScreenForView(ViewId id) const;
    /// The part of @p output that the user works in: the one of the active window, else the one below the pointer.
    /// Empty when the output has no parts.
    [[nodiscard]] QString partInUse(WorkspaceId workspace, OutputId output) const;
    /// Whether the user turned off the placement of @p workspace on this one part of an output.
    [[nodiscard]] bool isPartOff(WorkspaceId workspace, const QString& part) const;
    /// chooseWorkspaceLayoutMode() for @p part of @p output, or for the whole output when @p part is empty. "Off" acts
    /// only on the part, and another mode does not turn on the other parts and outputs.
    /// When the place does not get the mode, the result is the reason. Tiling without an algorithm is saved, and
    /// lacksAlgorithm() then tells it for the place. For another part or output of the workspace, the shell shows it.
    std::expected<void, LayoutModeFault> chooseLayoutModeOn(WorkspaceId workspace, OutputId output, const QString& part,
                                                            WorkspaceLayoutMode mode);
    /// Mode-agnostic counterpart of chooseLayoutModeOn(): accepts "off", canonical loaded modeIds
    /// ("snapping", "autotile", "scrolling", or any custom loaded plugin modeId), and legacy alias "tiling".
    std::expected<void, LayoutModeFault> chooseModeIdOn(WorkspaceId workspace, OutputId output, const QString& part,
                                                        const QString& modeId);
    /// The text for the user about @p fault, the reason why a place does not get @p mode.
    [[nodiscard]] static QString layoutModeFaultText(LayoutModeFault fault, WorkspaceLayoutMode mode);
    /// Mode-agnostic fault text for @p fault and canonical @p modeId (reads descriptor name from registry).
    [[nodiscard]] QString layoutModeFaultTextForModeId(LayoutModeFault fault, const QString& modeId) const;
    /// @p screenId, an output or a part of it, has the tiling mode, but it has no algorithm and gets no default one, so
    /// its windows do not tile.
    [[nodiscard]] bool lacksAlgorithm(WorkspaceId workspace, const QString& screenId) const;
    /// The parts of the split outputs of @p workspace, each with its `id` and the `layoutMode` that runs there.
    [[nodiscard]] QVariantList describeParts(WorkspaceId workspace) const;
    /// The id that the engine has for the screen of @p id.
    [[nodiscard]] QString screenIdForOutput(OutputId id) const;
    /// The windows that lose their places when their workspace shows, in the order in which the engine takes them out.
    /// These are the minimized windows, and the windows that got a float while their workspace was out of view.
    [[nodiscard]] QStringList windowIdsWithoutPlaceInView() const;
    /// The strips of the workspaces of @p output that scroll, for the overview. An output with parts has none, because
    /// its strips end at the edge of their part.
    void collectOverviewStrips(OutputId output, std::vector<OverviewStrip>& out) const;
    /// Adds the columns of the strip that @p screenId, an output or a part of one, has on @p workspace.
    void collectStripPlaces(const QString& screenId, WorkspaceId workspace, const QStringList& leftOut,
                            std::vector<OverviewStripPlace>& out) const;
    /// The zones and the windows in no zone of the workspaces of @p output that snap, for the overview.
    void collectOverviewZones(OutputId output, std::vector<OverviewZones>& out) const;
    [[nodiscard]] bool isInZone(ViewId view, const OverviewZone& zone) const;
    /// The name of @p part, a part of @p output: the one that the user gave it, or else its place, such as "left part".
    [[nodiscard]] QString partName(OutputId output, const QString& part) const;
    /// Puts @p view in @p zone of @p workspace on @p output. The windows in that zone get the place that
    /// @p view had: its zones, or no zone.
    void putInZone(ViewId view, OutputId output, WorkspaceId workspace, const OverviewZone& zone);
    /// Runs one action of the overview on the workspace that @p output shows: built-in actions ("snap-all", "retile",
    /// "promote", "expand-column", "equalize-columns", "edit-layout") for their owning built-in modes, or custom
    /// overview actions dispatched to the active mode engine via PlacementEngineBase::invokeModeAction(). When @p part
    /// names a split-screen part of @p output, the action targets that part. False for an unknown action, when launch
    /// fails, or without a running engine.
    bool runPlacementAction(const QString& action, OutputId output, const QString& part = {});
    /// Gives the compositor the animation switch of the placement settings, which own it. This ends a change from
    /// effects.setAnimations.
    void applyAnimationSetting();
    /// Turns the animations of the windows and of the overlays on or off, until applyAnimationSetting().
    void setAnimationsRunning(bool enabled);
    /// Synchronize the other Facet settings (profiles, decoration policy, tab indicators, layers, touchpad gestures)
    /// immediately.
    void syncFacetSettingsToEffects();

    [[nodiscard]] std::uint64_t interactiveResizeTransactionsStarted() const noexcept
    {
        return m_interactiveResizeTxCount;
    }

    /// Resolve a stableId (or raw view stableId) to a live ViewId.
    [[nodiscard]] ViewId resolveViewByWindowId(const QString& windowId) const noexcept;

    /// Build the canonical WindowTracker / engine ID for @p id (lowercase appId|stableId).
    [[nodiscard]] QString canonicalIdForView(ViewId id) const;
    /// The canonical ID by which the engine knows @p id. The tabs of a group have the ID of the first tab, because
    /// a group is one window for the engine.
    [[nodiscard]] QString engineWindowIdForView(ViewId id) const;
    /// How many UTF-8 ids isViewManagedByPlacement() converted to QString. A frame with the same views
    /// and outputs converts none (for tests and diagnostics).
    [[nodiscard]] std::uint64_t idTextConversionCount() const noexcept
    {
        return m_idTextConversions;
    }
    /// How many views and outputs hold cached id strings. A destroyed view and a removed output hold none.
    [[nodiscard]] std::size_t idTextCacheSize() const noexcept
    {
        return m_viewIdTexts.size() + m_outputNameTexts.size();
    }
    /// How many views hold the minimum size the engines last heard of (for tests). stop() and an
    /// unmap drop the rows.
    [[nodiscard]] qsizetype reportedMinSizeCount() const noexcept
    {
        return m_reportedMinSizes.size();
    }

    /// The target of a window that the tiling engine places. A maximized window covers the output of its tile, and
    /// takes the tile when it leaves the state.
    [[nodiscard]] LayoutTransactionTarget layoutTarget(ViewId id, RectI frame, const QString& screenId, bool resizing);
    /// layoutTarget() for a tile of the layout on @p screenId.
    [[nodiscard]] LayoutTransactionTarget tileTarget(ViewId id, const RectI& frame, const QString& screenId);
    /// layoutTarget() for a tile that a resize on @p output moves. The engine tells the part that has the tile, because
    /// a tile can go past the edge of its part in a resize.
    [[nodiscard]] LayoutTransactionTarget resizeTarget(ViewId id, const RectI& frame, OutputId output, bool resizing);
    /// A view when a resize starts.
    struct PreResizeView
    {
        ViewId view;
        RectI frame;
        RectI placeFrame; ///< Frame of its place, without a maximized or fullscreen state
        bool inState = false;
    };
    /// The layout of @p output that a cancelled resize goes back to. @p finalFrames are the last frames of the resize.
    void restoreLayoutBeforeResize(const QVector<PreResizeView>& views, const QHash<QString, QRect>& finalFrames,
                                   OutputId output);
    /// A tile that the engine gave during a resize of a tile on its output.
    struct SkippedTile
    {
        RectI frame;
        QString screenId;
    };
    /// Put the tiles that the resize held back into the layout that ends it. They are newer than the other targets.
    void takeSkippedTiles(std::vector<LayoutTransactionTarget>& targets);
    /// Apply a list of (windowId, QRect) updates in one atomic compositor LayoutTransaction.
    /// @p output is the output of the layout, or an invalid id when each frame tells its own.
    std::uint64_t applyAtomicLayout(const QVector<PhosphorEngine::WindowFrameProposal>& frames, bool resizing,
                                    OutputId output = {});

    // ── IPlacementDragObserver ───────────────────────────────────────────
    void onDragStarted(PhosphorCompositor::WindowId window, const QString& stableId,
                       const QRectF& frameGeometry) override;
    void onDragMoved(const QString& stableId, const QPointF& cursorPos) override;
    void onDragStopped(PhosphorCompositor::WindowId window, const QString& stableId, bool cancelled) override;

    // ── IPlacementScreenChangeObserver ───────────────────────────────────
    void onReplayCrossing(PhosphorCompositor::WindowId window, const QString& oldScreenId,
                          const QString& newScreenId) override;
    void onSettleVerdicts(const PhosphorProtocol::OutputSettleVerdictList& verdicts,
                          const QHash<QString, QString>& sources) override;
    void onScreenChangeFinished() override;

Q_SIGNALS:
    void viewOpened(Phosphor::ViewId id);
    void viewClosed(Phosphor::ViewId id);
    void viewFocused(Phosphor::ViewId id);
    /// The pointer went to another output while no view is active.
    void activeOutputChanged();
    void viewGeometryChanged(Phosphor::ViewId id);
    void viewMetadataChanged(Phosphor::ViewId id);
    void viewStateChanged(Phosphor::ViewId id);
    void workspaceChanged(Phosphor::WorkspaceId activeWorkspace);
    void workspacesUpdated();
    void workspaceLayoutModeChanged(Phosphor::WorkspaceId workspace);
    /// runningLayoutMode() can have a new answer for a workspace.
    void runningLayoutModesChanged();
    void tabGroupsChanged();
    /// A settings file of the engine has a mistake. @p message is ready to show, below
    /// PhosphorFsLoader::settingsFileMessageTitle(). start() can also find one, so connect before it.
    void engineFileMistake(const QString& message);
    void portalsChanged();
    void scratchpadsChanged();
    /// The window rules were loaded again, or the effect packs changed.
    void effectsReloaded();
    void outputAdded(Phosphor::OutputId id);
    void outputChanged(Phosphor::OutputId id);
    /// @p name is the name that the output had. The compositor does not have it any more.
    void outputRemoved(Phosphor::OutputId id, const QString& name);

private:
    static void cbOutputAdded(void* userData, OutputId id, const OutputHot& hot, const OutputCold& cold);
    static void cbOutputUpdated(void* userData, OutputId id, const OutputHot& hot, const OutputCold& cold);
    static void cbOutputAboutToBeRemoved(void* userData, OutputId id);
    static void cbOutputRemoved(void* userData, OutputId id);
    static void cbOutputWorkAreaChanged(void* userData, OutputId id, const OutputHot& hot, const OutputCold& cold);
    static RectI cbViewOpening(void* userData, ViewId id);
    static void cbViewMapped(void* userData, ViewId id);
    static void cbViewUnmapped(void* userData, ViewId id);
    static void cbViewDestroyed(void* userData, ViewId id);
    static void cbViewGeometryChanged(void* userData, ViewId id, const RectI& geometry);
    static void cbLayoutEndedByOrder(void* userData, ViewId id);
    static void cbViewOutputOrderAboutToRun(void* userData, ViewId id, OutputId targetOutput,
                                            WorkspaceId targetWorkspace, bool movesWholeGroup);
    static void cbViewOutputOrderFinished(void* userData, ViewId id, OutputId targetOutput, WorkspaceId targetWorkspace,
                                          bool movesWholeGroup, bool succeeded);
    static void cbViewGeometryChosen(void* userData, ViewId id);
    static void cbViewJoinedTabGroup(void* userData, ViewId id);
    static void cbViewFocusChanged(void* userData, ViewId id);
    static void cbOverviewZone(void* userData, ViewId view, OutputId output, WorkspaceId workspace,
                               const OverviewZone& zone);
    static void cbActiveOutputChanged(void* userData);
    static void cbViewMetadataChanged(void* userData, ViewId id);
    /// Gives @p id the frame of a zone, or takes it away, before the engine sends it to @p nextFrame. Then the client
    /// gets one size for both changes. @p nextFrame is empty when the window keeps its place.
    void updateZoneFrame(ViewId id, const RectI& nextFrame);
    /// Compares each window with the zones of the engine when the events of now are done.
    void queueZoneFrames();
    void syncZoneFrames();
    static void cbViewStateChanged(void* userData, ViewId id);
    static void cbViewFloatChosen(void* userData, ViewId id, bool isFloating);
    static void cbViewSizeHintsChanged(void* userData, ViewId id);
    static bool cbIsViewManagedByPlacement(void* userData, ViewId id);
    static RectI cbViewCrop(void* userData, ViewId id);
    static void cbStripPlaces(void* userData, OutputId output, std::vector<OverviewStripPlace>& out);
    static bool cbViewMoveResizeStarted(void* userData, ViewId id, bool isResize, std::uint32_t edges,
                                        const RectI& startGeometry);
    static void cbViewMoveResizeUpdated(void* userData, ViewId id, bool isResize, std::uint32_t edges, double pointerX,
                                        double pointerY, std::int32_t dxTotal, std::int32_t dyTotal);
    static void cbViewMoveResizeFinished(void* userData, ViewId id, bool isResize, bool cancelled);
    static void cbLayoutTransactionCompleted(void* userData, std::uint64_t txId, bool timedOut);
    static void cbFrameFinished(void* userData, std::uint64_t frameSequence);
    static void cbWorkspaceChanged(void* userData, WorkspaceId activeWorkspace);
    static void cbWorkspacesUpdated(void* userData);
    static void cbSessionLockedChanged(void* userData, bool locked);
    static void cbWindowSwitchChanged(void* userData);
    static bool cbWorkspaceHasSettings(void* userData, WorkspaceId id);
    static bool cbWorkspaceLayoutModeChanged(void* userData, WorkspaceId workspace, WorkspaceLayoutMode mode,
                                             std::string_view scriptId, bool chosen);
    static bool cbIsWorkspaceLayoutModeSaved(void* userData, WorkspaceId workspace);
    static void cbTabGroupsChanged(void* userData);
    static void cbPortalsChanged(void* userData);
    static void cbScratchpadsChanged(void* userData);
    static void cbActivationRequested(void* userData, ViewId id, std::string_view appId);
    static bool cbPointerSwipeBegin(void* userData, std::uint32_t timeMs, std::uint32_t fingers);
    static bool cbPointerSwipeUpdate(void* userData, std::uint32_t timeMs, double dx, double dy);
    static bool cbPointerSwipeEnd(void* userData, std::uint32_t timeMs, bool cancelled);
    static bool cbPointerPinchBegin(void* userData, std::uint32_t timeMs, std::uint32_t fingers);
    static bool cbPointerPinchUpdate(void* userData, std::uint32_t timeMs, double dx, double dy, double scale,
                                     double rotation);
    static bool cbPointerPinchEnd(void* userData, std::uint32_t timeMs, bool cancelled);
    static bool cbPointerHoldBegin(void* userData, std::uint32_t timeMs, std::uint32_t fingers);
    static bool cbPointerHoldEnd(void* userData, std::uint32_t timeMs, bool cancelled);
    static void cbPointerGestureCancelled(void* userData, std::uint32_t timeMs);

    /// Tells the engine the size of an output in pixels, and none while the output is off.
    void reportPixelSize(const OutputHot& hot, const OutputCold& cold);
    void handleOutputAdded(OutputId id, const OutputHot& hot, const OutputCold& cold);
    void handleOutputUpdated(OutputId id, const OutputHot& hot, const OutputCold& cold);
    void handleOutputAboutToBeRemoved(OutputId id);
    /// The output of @p screenId is there, but off.
    [[nodiscard]] bool isOutputOff(const QString& screenId) const;
    /// The screen of the window @p windowId while its output is off, else an empty text
    [[nodiscard]] QString waitingScreenOf(const QString& windowId) const;
    /// The live screen ID of @p windowId, or empty when unmapped or without an enabled output.
    [[nodiscard]] QString windowScreenOf(const QString& windowId) const;
    /// Records the state of the windows on an output that goes away or off, so they get their places back with it.
    void capturePlacesOnOutput(OutputId id);
    void handleOutputRemoved(OutputId id);
    void handleOutputWorkAreaChanged(OutputId id, const OutputHot& hot, const OutputCold& cold);
    [[nodiscard]] RectI handleViewOpening(ViewId id);
    void handleViewMapped(ViewId id);
    void handleViewUnmapped(ViewId id);
    /// The engine forgets the windows of the last session when it knows the first open window. It refuses an empty
    /// list.
    void forgetClosedWindows(ViewId opening = {});
    void handleViewDestroyed(ViewId id);
    void handleViewGeometryChanged(ViewId id, const RectI& geometry);
    /// The window stays on its output, and the engine can have its place on the output of the ended layout.
    void handleLayoutEndedByOrder(ViewId id);
    void handleViewOutputOrderAboutToRun(ViewId id, OutputId targetOutput, WorkspaceId targetWorkspace,
                                         bool movesWholeGroup);
    void handleViewOutputOrderFinished(ViewId id, OutputId targetOutput, WorkspaceId targetWorkspace,
                                       bool movesWholeGroup, bool succeeded);
    void handleViewGeometryChosen(ViewId id);
    void handleViewJoinedTabGroup(ViewId id);
    void cancelPendingOutputMove(ViewId id, bool markTouched, bool deferCrossingFromPreMove,
                                 bool clearDeferred = false);
    void transferPendingOutputMove(ViewId fromHolder, ViewId toHolder);
    [[nodiscard]] bool hasActiveUserOutputOrder(ViewId holder) const noexcept;
    struct PendingOutputMove
    {
        OutputId targetOutput;
        QString targetOutputName;
        WorkspaceId targetWorkspace;
        ViewId movedTab;
        QString preMoveScreen;
        QString preMoveEngineScreen;
        OutputId preMoveOutput;
        std::uint64_t orderEpoch = 0;
        bool waitingForDragEnd = false;
        bool crossedOtherOutput = false;
    };
    void executePendingOutputMoves();
    void executePendingOutputMove(ViewId holder, const PendingOutputMove& pending);
    void handleViewFocusChanged(ViewId id);
    void handleViewMetadataChanged(ViewId id);
    void handleViewStateChanged(ViewId id);
    bool handleViewMoveResizeStarted(ViewId id, bool isResize, std::uint32_t edges, const RectI& startGeometry);
    void handleViewMoveResizeUpdated(ViewId id, bool isResize, std::uint32_t edges, double pointerX, double pointerY,
                                     std::int32_t dxTotal, std::int32_t dyTotal);
    void handleViewMoveResizeFinished(ViewId id, bool isResize, bool cancelled);
    /// What a window has at the start of its move, and what the move kept from it.
    struct MoveStart
    {
        ViewId holder; ///< See tileHolderFor()
        QRect zone;
        QString screenId;
        RectI workArea;
        OutputId output;
        RectI ownFrame; ///< Its own frame, when it has a tile or a zone
        QString engineScreenId;
        bool floated = false; ///< A key or a command floated the window during the move
        bool missedTile = false; ///< The layout can have changed while the user held the window, and it left it out
    };
    /// The layout of @p screenId can have another tile for the window that the user holds.
    void noteLayoutChange(const QString& screenId);
    /// Gives the engine the windows for a rule picker, the topmost one of each class.
    void provideRunningWindows();
    /// The engine gives all tiles of the screen of @p id again.
    void layOutAgain(ViewId id);
    /// The user cancelled the move of @p id. No layout had it during the move, so its tile or zone can be another one.
    void takePlaceAfterCancel(ViewId id, const MoveStart& start);
    /// The name of @p id for a drag in the engine, or @p stableId when it has none.
    [[nodiscard]] QString dragIdFor(ViewId id, const QString& stableId) const;
    /// Begins the drag of @p id in the engine with the name @p dragId.
    void beginEngineDrag(ViewId id, const QString& dragId);
    /// Cancels the drag in the engine when it began with another name than @p dragId, and gives that name.
    QString cancelEngineDragOfOldName(const QString& dragId);
    /// Begins the drag that runs again when the dragged group has another first tab, and so another name.
    void renameEngineDrag();
    /// Gives the window with the name @p dragId its place in the layout when it left the group that the user drags.
    void layOutTabThatLeft(const QString& dragId);
    /// The move of @p id ended, and the window floated during it. It gets its own size at the pointer, or its own frame
    /// when the user cancelled the move.
    void endHeldFloat(ViewId id, const MoveStart& start, bool cancelled);
    [[nodiscard]] RectI workAreaForView(ViewId id) const;
    /// The zone that the engine gives @p id now, or that of its tab group.
    [[nodiscard]] PhosphorProtocol::WindowGeometryList zoneGeometryFor(ViewId id) const;
    void handleLayoutTransactionCompleted(std::uint64_t txId, bool timedOut);
    void handleFrameFinished(std::uint64_t frameSequence);
    [[nodiscard]] bool canDispatchInteractiveResizeTx(bool allowSupersedeOtherTx) const noexcept;
    void dispatchInteractiveResizeFrames(const QVector<PhosphorEngine::WindowFrameProposal>& frames);
    void handleWorkspaceChanged(WorkspaceId activeWorkspace);
    void handleWorkspacesUpdated();
    bool handleWorkspaceLayoutModeChanged(WorkspaceId workspace, bool chosen);
    /// Tells the engine which workspace each output shows.
    void reportScreenDesktops();
    void handleTabGroupsChanged();
    void handlePortalsChanged();
    void handleScratchpadsChanged();
    /// Put the windows of a workspace out of view back into their zones. The engine lays out only the workspace that a
    /// screen shows, and no switch of the workspace does it later.
    void layOutHiddenZones(WorkspaceId workspace, const QStringList& screenIds, int desktop);
    /// False when the engine cannot save its lists. The end of "off" is one write, and "off" is one for each list: the
    /// refused one and the ones after it stay as they were. @p isPartial is true then when a list before it was saved.
    [[nodiscard]] bool setWorkspacePlacementDisabled(const QStringList& screens, int desktop, bool disabled,
                                                     bool* isPartial = nullptr);
    /// Turns the placement of @p workspace on one part of an output on or off. The lists of the engine keep it.
    bool setPartOff(WorkspaceId workspace, const QString& part, bool off);
    /// The tiling algorithm that the mode of @p workspace names. Empty without one, or when the engine does not have
    /// it.
    QString requestedAlgorithm(WorkspaceId workspace) const;
    /// The next choice of a mode for @p workspace is not a repeat, and it turns @p screenIds on in all lists.
    void noteUnsavedMode(WorkspaceId workspace, const QStringList& screenIds);
    /// The outputs that show @p workspace or can show it.
    [[nodiscard]] std::vector<OutputId> outputsOfWorkspace(WorkspaceId workspace) const;
    /// Lays out the windows that can have moved while @p screenIds were off. The caller applies the assignments of
    /// @p shown, which the function adds to.
    void layOutAfterOff(WorkspaceId workspace, const QStringList& screenIds, QSet<QString>& shown);
    /// Shows why the mode that applies to @p place does not run there, when it is off.
    void showModeInEffectOff(WorkspaceId workspace, const QString& place, OutputId output);
    /// The choice of a mode with a key, or of the next one when @p mode is null. When the place that the user works in
    /// does not get the mode, nothing changes and the shell shows the reason. Tiling without an algorithm is saved, and
    /// the shell shows that it has no layout. A refused "off" of a part can stay in some lists, and the next choice
    /// repairs them.
    LayoutModeKeyResult handleLayoutModeKey(WorkspaceId workspace, OutputId output, const WorkspaceLayoutMode* mode,
                                            std::string_view scriptId);
    /// Why @p screenId, an output or a part of it, would not get @p mode on @p workspace. Nothing changes.
    [[nodiscard]] std::optional<LayoutModeFault> layoutModeFault(WorkspaceId workspace, const QString& screenId,
                                                                 WorkspaceLayoutMode mode) const;
    [[nodiscard]] bool isLayoutModeEnabled(WorkspaceLayoutMode mode) const;
    void showLayoutModeFault(LayoutModeFault fault, WorkspaceLayoutMode mode, OutputId output);
    /// An output of @p workspace where lacksAlgorithm() is true, @p first before the others.
    [[nodiscard]] std::optional<OutputId> outputWithoutAlgorithm(WorkspaceId workspace, OutputId first) const;
    /// The mode that the key for the next mode gives @p place, an output or a part of it, and why it does not.
    struct NextLayoutMode
    {
        WorkspaceLayoutMode mode;
        std::optional<LayoutModeFault> fault;
    };
    /// It passes over each mode that is off in the settings or for the screen.
    [[nodiscard]] NextLayoutMode nextLayoutModeOn(WorkspaceId workspace, const QString& place) const;
    /// Runs @p choose, a choice of a mode on @p place, an output or a part of it. The mode is the one of the whole
    /// workspace, but the choice ends "off" only on that place.
    bool chooseOnPlace(WorkspaceId workspace, const QString& place, const std::function<bool()>& choose);
    /// The entries that all lists of disabled workspaces have, which is what "off" writes: "<screen>/<number>".
    [[nodiscard]] QStringList offEntries() const;
    /// The entries of the outputs of @p partEntries that "off" of the whole workspace wrote with them.
    [[nodiscard]] QStringList outputEntriesOf(const QStringList& partEntries) const;
    /// Removes @p entries from all lists of disabled workspaces. Returns false when a save is refused.
    bool removeOffEntries(const QStringList& entries);
    /// The entries that keep @p screens off on @p desktop.
    [[nodiscard]] QStringList offEntriesOf(const QStringList& screens, int desktop) const;
    /// The row can be shorter now, so no "off" of a used workspace that went away stays for the next one.
    void forgetOffOfRemovedWorkspaces();
    void noteShownWorkspaces(); ///< See m_usedWorkspaces
    /// The parts of an output are different ones now, so no "off" of an old part stays.
    void handleSplitChanged(const QString& screenId);
    /// Why the engine gets the mode of a workspace
    enum class ModeChange : std::uint8_t {
        /// The workspace keeps its mode, and an output came on, also at a start. It gets the mode only when nothing
        /// else chose one for it: the settings, a rule, also one that the user switched off, or a switch for this
        /// session.
        Reapplied,
        /// The mode comes from a saved session. It turns its rule on and ends a mode for this session, but a desktop or
        /// a part that is off stays off.
        Restored,
        /// The user picked the mode while no output was on. It turns the placement on as Chosen does, but the workspace
        /// has the mode already, so nobody can refuse it.
        ChosenBefore,
        Chosen, ///< The user picks the mode, and then the placement of the workspace is on again.
    };
    /// False when the engine cannot save a mode that the user picked.
    /// @p only has the screens that get the mode. It is empty for all of them, but ModeChange::Reapplied needs it.
    bool applyWorkspaceLayoutMode(WorkspaceId workspace, ModeChange change, const QStringList& only = {});
    /// Gives the outputs that came on since the last call the modes of the workspaces.
    void reapplyLayoutModes();
    /// The workspace has a mode for an output that comes on, or it gave an output one that ends there.
    [[nodiscard]] bool hasModeToApply(WorkspaceId workspace) const;
    /// Gives a workspace that moved to another output its mode there.
    void applyModesOfMovedWorkspaces();
    /// Applies a custom non-built-in placement mode @p modeId across @p places of @p workspace in one atomic write.
    std::expected<void, LayoutModeFault> applyCustomModeOn(WorkspaceId workspace, const QStringList& places,
                                                           bool isSinglePart, const QString& modeId);
    /// The screen still has the mode that the workspace gave it. The user can have picked another layout for it.
    [[nodiscard]] bool isModeOfWorkspace(WorkspaceId workspace, const QString& screenId) const;
    bool handlePointerSwipeBegin(std::uint32_t timeMs, std::uint32_t fingers);
    bool handlePointerSwipeUpdate(std::uint32_t timeMs, double dx, double dy);
    bool handlePointerSwipeEnd(std::uint32_t timeMs, bool cancelled);
    bool handlePointerPinchBegin(std::uint32_t timeMs, std::uint32_t fingers);
    bool handlePointerPinchUpdate(std::uint32_t timeMs, double dx, double dy, double scale, double rotation);
    bool handlePointerPinchEnd(std::uint32_t timeMs, bool cancelled);
    bool handlePointerHoldBegin(std::uint32_t timeMs, std::uint32_t fingers);
    bool handlePointerHoldEnd(std::uint32_t timeMs, bool cancelled);
    void handlePointerGestureCancelled(std::uint32_t timeMs);

    void connectRuntimeSignals();
    void initEffectsRuntime();
    void shutdownEffectsRuntime();
    void syncInitialOutputsAndViews();
    void publishViewMetadata(ViewId id);
    [[nodiscard]] PhosphorRules::WindowQuery buildWindowQuery(ViewId id) const;
    void evaluateWindowRules(ViewId id, bool isInitialOpen);
    void reevaluateAllWindowRules();
    void clearWindowRuleState(ViewId id);
    [[nodiscard]] bool effectiveKeepFloatingAboveForScreen(const QString& screenId) const;
    void syncTabIndicatorConfigFromSettings();
    void syncGestureConfigFromSettings();
    void syncDecorationPolicyFromSettings();
    void syncShaderAndMotionTreesFromSettings();
    void syncDecorationTreeFromSettings();
    [[nodiscard]] QString canonicalIdForView(const ViewCold& vc) const;
    [[nodiscard]] QString canonicalIdFromTexts(const QString& stableId, const QString& appId,
                                               CompositeIdCache* compositeCache = nullptr) const;
    [[nodiscard]] QString screenIdForView(ViewId id) const;
    /// The part of the split screen @p screenId that has the center of the own frame of @p id, or @p screenId.
    [[nodiscard]] QString screenPartOf(ViewId id, const QString& screenId) const;
    /// The user dropped @p id. When no layout took it there, it leaves the screen that still holds it.
    void settleDroppedView(ViewId id);
    /// The name that the engines use on @p screenId for the window or its tab group. On a split screen, that is one of
    /// its parts.
    [[nodiscard]] QString engineScreenFor(ViewId id, const QString& screenId) const;
    /// The QString form of a UTF-8 id of the core, converted once and again only when the bytes change.
    struct IdText
    {
        std::string utf8;
        QString text;
    };
    struct ViewIdTexts
    {
        IdText stableId;
        IdText appId;
        /// For a view that the window tracker does not know.
        CompositeIdCache composite;
    };
    [[nodiscard]] const QString& idText(IdText& cache, std::string_view utf8) const;
    [[nodiscard]] QString screenIdAtRect(const RectI& rect) const;
    /// Snaps the window that the user chose in Snap Assist to the zone at @p zone.
    void snapChosenWindow(const QString& windowId, const QString& zoneId, const QRect& zone);
    [[nodiscard]] bool isManagedScreen(const QString& screenId) const;
    /// The id of @p id for the engines, from the caches of the frame path.
    [[nodiscard]] QString cachedCanonicalId(ViewId id) const;
    [[nodiscard]] WorkspaceLayoutMode cachedLayoutMode(WorkspaceId workspace, const QString& screenId) const;
    /// Tells the engine the frame of a window. A tile and a float have different borders, so the same @p content can
    /// have another frame, and the engine must not take that for a move. @p holder is the view that the engine knows.
    void reportFrame(ViewId holder, const QString& stableId, const RectI& content, const RectI& frame);
    /// Gives the window the frame of its tile or its zone before it takes @p nextFrame.
    void takeFrameOfPlace(ViewId id, const RectI& nextFrame);
    [[nodiscard]] bool scrollAxisVerticalForScreen(const QString& screenId) const;
    struct GestureTarget
    {
        OutputId output;
        QString screenId;
        RectI workArea;
        PhosphorEngine::TouchpadGestures::PlacementMode mode = PhosphorEngine::TouchpadGestures::PlacementMode::None;
        bool stripVertical = false;
    };
    [[nodiscard]] bool resolveGestureTarget(GestureTarget& out) const;
    [[nodiscard]] OutputId outputIdForScreenId(const QString& screenId) const noexcept;
    void cancelActiveTouchpadGesture();
    void resetTouchpadGestureState();
    void replayBufferedSwipeToClients();
    void finishAndDispatchGestureOutcome(const PhosphorEngine::TouchpadGestures::GestureOutcome& outcome);
    [[nodiscard]] QSize effectiveMinSizeForView(ViewId id) const;
    /// Give the placement engines the view's effective minimum size when it differs from
    /// the one they were last given: a client size-hint change, or a decoration inset change.
    void reportMinSizeIfChanged(ViewId id);
    /// The view's effective minimum size, recorded as the one the engines were last given.
    /// Every open and screen-crossing path takes the minimum it sends from here, at the
    /// point it sends it.
    [[nodiscard]] QSize minSizeForEngines(ViewId id);
    void recordEngineMoveTargets(const std::vector<LayoutTransactionTarget>& targets);
    [[nodiscard]] QString takePendingEngineScreen(ViewId id, const QString& currentScreen,
                                                  const QHash<std::uint64_t, std::uint64_t>* extraHolders = nullptr);
    /// Why the engine gives the frames of a list of windows.
    enum class FrameCause : std::uint8_t {
        /// The user or the engine gives the windows other places.
        Place,
        /// The windows keep their zones, for example after a change of the gap. A maximized one keeps its area.
        Restate,
        /// The same as Restate, only for the windows that show in a zone and that nothing holds.
        Reapply,
    };
    /// The frame to show for a window that the engine puts at @p frame while the user did nothing with it, as the
    /// partner of a swap too. A maximized window keeps the area of @p output, and goes to @p frame when it leaves the
    /// state.
    [[nodiscard]] RectI restatedFrame(ViewId view, const RectI& frame, OutputId output) const;
    void applyWindowGeometries(const PhosphorProtocol::WindowGeometryList& geometries, FrameCause cause);
    void applyEngineFloatingState(ViewId vid, bool isFloating);
    /// Tells the engine of a view that floats while the engine has a place for it, or floats it only for a minimize.
    /// The engine hears of no float on a workspace out of view, and of none that the view had before it knew the view.
    void reportFloat(ViewId id);
    /// Gives a view that is shown again the float that the engine did not end.
    void takeFloatLeftByMinimize(ViewId id);
    /// The workspace or the window changed. Reports a float that the engine refused while the window was hidden.
    void reportRefusedFloat(ViewId id);
    /// The window lost its place on a workspace out of view, or got it back. Tiling then lays that workspace out again.
    void queueHiddenLayoutsOf(ViewId id);
    /// The new frames of a workspace out of view, so that its windows can draw them before the workspace shows.
    void applyHiddenTiles(const PhosphorProtocol::TileRequestList& requests);
    /// Asks again for the layouts of the windows that applyHiddenTiles() left out and that do not show any more.
    void queueSkippedHiddenLayouts();
    struct WantedFloat;
    /// Keeps the choice of the user until an engine can take it. A choice for a window that does not show can be one
    /// @p isForAll workspaces of it.
    void holdRefusedFloat(ViewId id, bool isFloating, bool isForAll);
    /// The mode of a workspace in view changed, and a choice can wait for that mode.
    void reportRefusedFloatsInView();
    void queueRefusedFloatsInView();
    /// The same for a float in a tiling mode of which no engine knows, for example one from the session of the client.
    void holdUnknownFloat(ViewId id);
    /// The engine took a choice for the workspace in view.
    void dropRefusedFloatInView(ViewId id);
    /// Tells the engine that the user floats the window, or ends its float.
    void reportChoice(ViewId id, bool isFloating, bool isForAll);
    /// The user asks for a float, or for its end, and the window has that state already.
    void handleViewFloatChosen(ViewId id, bool isFloating);
    /// Whether @p wanted counts in the mode that runs on the workspace of the window.
    [[nodiscard]] bool countsNow(ViewId id, const WantedFloat& wanted) const;
    /// The choice that the engine still has to hear of on the workspace of now, or null.
    [[nodiscard]] const WantedFloat* wantedFloatNow(ViewId id) const;
    [[nodiscard]] bool isOnSeveralWorkspaces(ViewId id) const;
    /// A window that was minimized or fullscreen during a switch takes the float of the workspace that shows now.
    void endFloatOfBefore(ViewId member);
    /// Whether the float that the engine still has to hear of is one of another workspace than the one in view.
    [[nodiscard]] bool isRefusedElsewhere(ViewId id) const;
    /// A window on several workspaces has its own float on each. It gets the one of the workspace that shows now.
    void takeFloatOfWorkspace(ViewId id);
    /// Whether the engine of the tiling mode that runs for @p id knows its float as one of the user.
    [[nodiscard]] bool isFloatOfUserInTiling(ViewId id) const;
    /// The engine knows who made a float that it brings back, for example after a restart.
    void takeChoiceOfEngine(ViewId id);
    /// Gives a window the zone that waits in its record for the workspace of now. No engine told of the end of its
    /// float, so none gives it the zone.
    void takeZoneOfRecord(ViewId id);
    /// Ends the float of a window that got a zone. The engine tells no end of a float that it does not know: that of
    /// another workspace, or one from the session of the client.
    void endFloatInZone(ViewId id);
    /// Whether the engine still has to hear of the float. A float in a tiling mode ends when the workspace snaps.
    [[nodiscard]] bool isRefusedFloat(ViewId id) const;
    /// True when the window @p id shows and the engine has it without a float.
    [[nodiscard]] bool isFloatEndTaken(ViewId id) const;
    /// The workspace in view if the shown tab of the group of @p id is on it, else the own workspace of that tab.
    [[nodiscard]] WorkspaceId workspaceOfGroup(ViewId id) const;
    /// The mode that runs on workspaceOfGroup().
    [[nodiscard]] WorkspaceLayoutMode layoutModeOfGroup(ViewId id) const;
    /// The engine of @p screenId takes the window as a floating one. An engine that has it elsewhere lets go of it.
    void floatOnScreen(ViewId id, const QString& screenId);
    /// The user dropped a window that floated by choice. It goes on floating where it is, unless the drop placed it.
    void keepFloatAfterDrop(ViewId id);
    /// The engine @p engineId let go of @p windowIds. A window that the user floated there keeps its float.
    void noteReleasedTiles(const QStringList& windowIds, const QString& engineId);
    /// The user did not ask for the float of the tab group of @p vid, or of @p vid alone.
    void markFloatWithoutChoice(ViewId vid);
    /// What the engine says about a window that opens.
    struct OpeningPlace
    {
        ViewId view;
        RectI frame{};
        OutputId output{};
        bool isZone = false;
        bool isSizeOnly = false;
        bool isFloating = false;
        bool hasRecordOfFloat = false; ///< The float is one that the window had before
        bool hasOwnSize = false; ///< The window keeps the size that its client chose
        bool isOnlyOutput = false; ///< A maximized window goes to the output without a frame
        RectI zoneContent{}; ///< The content for the frame at the first configure, empty when the client chooses
        /// The record of the earlier window that this one got. It goes back when the window cannot have the place.
        std::optional<PhosphorEngine::WindowPlacement> takenRecord{};
        WorkspaceId workspaceBefore{}; ///< Where the window was before a rule moved it
    };
    /// A dialog, or a window with a parent.
    [[nodiscard]] bool isDialogOrChild(ViewId id) const;
    /// A dialog, a window with a parent, or one that its client keeps above the others.
    [[nodiscard]] bool isLeftOutOfZones(ViewId id) const;
    /// True for a window that the engine can place when it opens. The others open where they are, as in the effect.
    [[nodiscard]] bool canAskForPlace(ViewId id) const;
    /// The workspace that the rule action @p route names for the window @p id, by its id or else by its name. Of
    /// workspaces with the same name, the one on the output of a rule counts first, then the one on the output of the
    /// window. Invalid when none has the id or the name.
    [[nodiscard]] WorkspaceId workspaceOfRoute(ViewId id, const PhosphorRules::RuleAction& route);
    /// The routes that the rules give a window that opens. The engine asks the same rules, with the same facts of the
    /// screen.
    [[nodiscard]] PhosphorRules::ResolvedActions rulesForOpening(ViewId id) const;
    /// The screen of a rule for an output in @p rules: an output, or one of its parts. Empty when it is not there.
    [[nodiscard]] QString screenOfScreenRule(const PhosphorRules::ResolvedActions& rules) const;
    /// The screen that a rule gives the window @p id, empty when no rule does. A workspace that shows on one output
    /// decides the output itself.
    [[nodiscard]] QString screenOfRules(ViewId id);
    /// True when @p id has no app ID yet, and a rule for an app ID can change how the engine opens a window.
    [[nodiscard]] bool waitsForAppId(ViewId id) const;
    /// True when @p current is @p screenId or a part of it.
    [[nodiscard]] static bool isOnScreen(const QString& current, const QString& screenId);
    /// @p frame at the same place of the screen @p to as it has on the screen @p from. Empty when one has no area.
    [[nodiscard]] RectI carriedFrame(const RectI& frame, const QString& from, const QString& to) const;
    /// Sends the window that opens to the workspace of a rule, and tells the engine where that is. Gives the position
    /// of the workspace, or 0 when no workspace has the id or the name.
    int routeToWorkspace(const QString& windowId, const PhosphorRules::RuleAction& route, QString* screenId);
    /// Applies the rules for a workspace and an output to a window that opens and that no engine places.
    void routeByRules(ViewId id);
    /// The rules for an output and a workspace count no more. An engine that takes the window later leaves it where it
    /// is, so the user can move it. The engine forgets this when the window closes.
    void endOpenRouting(ViewId id);
    /// The output and the workspace where a window has its rules waiting. A tab is where the shown tab of its group is.
    struct RulePlace
    {
        QString screen;
        WorkspaceId workspace;
        bool operator==(const RulePlace&) const = default;
    };
    [[nodiscard]] RulePlace rulePlaceFor(ViewId id) const;
    /// The user moved the window, and all tabs of its group with it. The rules of those that still wait count no more.
    void endWaitingRules(ViewId id);
    /// Ends the waiting rules of a window that has another output or workspace, if somebody moved it there.
    void updateWaitingRules(ViewId id);
    /// The window gets another output or workspace because its output came back or has another area, or because it
    /// leaves or enters fullscreen or maximized. The user does not move it.
    [[nodiscard]] bool isMovedByItsOutputOrState(ViewId id) const;
    /// Asks the engine for the place of a window that opens. The answer is only for the caller, and nothing moves,
    /// except that a window rule can send the window to another workspace.
    [[nodiscard]] OpeningPlace askForPlace(ViewId id);
    /// The place of @p place at this moment. The zones, the outputs and the window can change until the client maps it.
    [[nodiscard]] OpeningPlace refreshedPlace(OpeningPlace place);
    /// Takes the zone from the window of @p place, and keeps the record for the next window of the app.
    void giveBackPlace(const OpeningPlace& place);
    /// Gives the window that maps now the place @p place, before the user sees it.
    void takeOpeningPlace(const OpeningPlace& place);
    /// Forgets the record of a window that closed without a zone and that the user did not float. The engine keeps
    /// such a window as a float, and the next window would open as one.
    void dropRecordOfFreeWindow(const QString& windowId);
    /// Forgets the record of the last session that the window which opens now took over.
    void dropUsedRecord();
    /// Remembers which placement records come from the session file.
    void noteRecordsOfLastSession();
    /// The own frame in the record that a new window gets from a window of the last session. Empty without one. A
    /// restored tile also gets the record of a window that closed in this session.
    [[nodiscard]] QRect ownFrameFromRecord(const QString& windowId, const QString& screenId, bool hasTileGeometry);
    /// Stores the frame of @p id as its own one, before an engine gives it a place. A frame that is stored already
    /// stays.
    void storeOwnFrame(ViewId id);
    /// Stores the frame of a window that no engine places. The frame of a tile that the window left does not count
    /// until the user moves the window (@p isFromUser).
    void noteFreeFrame(ViewId id, bool isFromUser);
    /// The same after the engine answers.
    void queueFreeFrame(ViewId id, bool isFromUser);
    /// Keeps the own frame of a tile that unmaps, because the engine takes the view for a new window when it maps
    /// again.
    void keepFrameForRemap(ViewId id);
    /// The own frame of a window that an engine placed, in the area of its screen. Empty when it has none.
    [[nodiscard]] RectI ownFrameOf(ViewId id) const;
    /// Gives a window that floats now its own size and place, within the size limits of the client.
    void giveFloatItsFrame(ViewId given);
    /// A maximized or fullscreen window keeps its area, and takes @p own when it leaves the state.
    void keepFrameForStateEnd(ViewId id, RectI own);
    /// Moves a floating window, which is the tab that shows in a group. A window that has the geometry already gets no
    /// message.
    void moveFloat(const LayoutTransactionTarget& target);
    /// The same as giveFloatItsFrame() for a window that floated while it was minimized, when it shows again.
    void giveMinimizedFloatItsFrame(ViewId id);
    /// Puts a window that floated on a hidden workspace back in its zone. The engine kept the zone, so it sends no
    /// geometry.
    void giveKeptZoneItsFrame(ViewId id);
    /// @p content within the size limits of the client. A changed size moves back into the usable area.
    [[nodiscard]] RectI fitToClientLimits(ViewId id, const RectI& content) const;
    /// The view that holds the tile of @p id in the engines: the first tab of its group, or @p id itself.
    [[nodiscard]] ViewId tileHolderFor(ViewId id) const;
    /// The engine has no tile for a modal dialog. This is the window with a tile that the dialog blocks, or @p id.
    [[nodiscard]] ViewId tiledWindowFor(ViewId id) const;
    /// True for a tab that left its group just now and needs no move of a tile to @p screen: the tile of the group is
    /// there already, or the tab gets its own when the change of the group arrives.
    [[nodiscard]] bool leftGroupWithTileOn(ViewId id, const QString& screen) const;
    /// Opens @p id in the engine that places its screen, when it is a window that an engine can place.
    void openInEngine(ViewId id);
    /// Holds the tile of a fullscreen window in the engine, or gives the tile back to the window.
    void setEngineFullscreenHold(ViewId id, bool held);
    /// Announces each open window on @p screens that the tiling engines can place and do not hold yet.
    /// With @p onlyViews, no other window counts.
    void announceOpenWindows(const QSet<QString>& screens, const QSet<std::uint64_t>& onlyViews = {});
    /// Gives each open window on @p screens its place again after a state that kept it out of the layout. The engine
    /// lays out around a fullscreen or minimized window and sends it no geometry.
    void restorePlaces(const QSet<QString>& screens);
    /// Keeps one window per tab group in the engines, so that a group is one tile or one column.
    void syncTabGroupTiles();
    /// The first tab @p closed of a group in a zone closes. The tab @p id, which the engine knows the group by now, or
    /// which is alone now, takes the zone.
    void takeZoneOfClosedTab(ViewId id, ViewId closed);
    /// The same for the zones that wait, because their workspace is off or tiles now. The record of the closed window
    /// has them, and the engine reads the record when the workspace snaps again. @p vh is the shown tab of the group.
    void takeWaitingZoneOfClosedTab(const QString& windowId, const QString& closedId, const ViewHot& vh);
    /// Gives a view back a free frame size where it stands. The engine keeps no position for it.
    void restoreFreeSize(ViewId vid, int width, int height);
    void handleWindowScreenCrossing(ViewId id, const QString& prevScreen, const QString& currentScreen);
    /// Sends the tiled states to the clients whose views the tiling handler tiled or untiled.
    void syncTiledStates();
    /// A layout of the strip on @p screenId says if the column of @p id is maximized, and the window takes that state.
    /// False when the strip has not heard of the state of the window, which giveMaximizeToStrip() then tells.
    [[nodiscard]] bool takeMaximizeOfStrip(ViewId id, const QString& screenId, bool maximized);
    /// Maximizes the column of @p id on a scrolling screen, or ends that, as the window has it now. The strip is the
    /// one that decides. When it refuses, the window goes back to the state of the strip.
    /// False when no strip lays it out now.
    bool giveMaximizeToStrip(ViewId id);
    void syncLiveViewScreens();
    /// Takes the place of each window that waits for its rule as it is now. The outputs moved it, not the user.
    void syncWaitingRules();
    /// An output came or came on, and the compositor gave it its windows.
    void handleWindowsOnNewOutput();
    [[nodiscard]] static PhosphorEngine::ResizeEdges toResizeEdges(std::uint32_t xdgEdges) noexcept;
    [[nodiscard]] int activeQtModifiers() const noexcept;
    [[nodiscard]] int activeQtMouseButtons() const noexcept;

    Compositor* m_compositor = nullptr;
    PlacementControllerOptions m_options;
    PhosphorHost m_host;
    PhosphorPhysicalScreenSource* m_screenSource = nullptr;
    PhosphorPanelSource* m_panelSource = nullptr;
    PhosphorVirtualDesktopBackend* m_desktopBackend = nullptr;
    std::unique_ptr<InProcessOverlayManager> m_overlayManager;
    std::unique_ptr<OverviewView> m_overviewView;
    std::unique_ptr<SwitcherView> m_switcherView;
    /// Workspaces whose placement this controller turned off (WorkspaceLayoutMode::Off).
    std::unordered_set<std::uint64_t> m_offWorkspaces;
    /// The parts that stay off during a choice of the user (chooseOnPlace()).
    QStringList m_partsKeptOff;
    /// The output or the part of a choice of the user (chooseOnPlace()). Empty for a choice for the whole workspace.
    QString m_chosenPlace;
    /// A choice of the user runs that can end in tiling. Its caller tells where tiling has no algorithm, so the engine
    /// does not.
    bool m_isTilingChoice = false;
    /// The outputs and parts whose change the last mode key gave the engine, which tells where the mode is off.
    QSet<QString> m_screensOfKey;
    std::size_t m_rowSize = 0; ///< The number of workspaces at the last change of the row
    /// Workspaces that showed, or got a part that is off, since the start. A spare one that comes and goes is not here.
    std::unordered_set<std::uint64_t> m_usedWorkspaces;
    /// The workspace that each output showed at the last change, by the raw ID of the output.
    std::unordered_map<std::uint64_t, WorkspaceId> m_shownWorkspaces;
    /// The parts of each split output, for the changes of the split.
    QHash<QString, QStringList> m_parts;
    /// Workspaces whose mode the engine did not save, or not completely. Only a saved choice of the user ends the mark.
    /// Each has the outputs and parts of which an entry of "off" can be in some of the lists.
    std::unordered_map<std::uint64_t, QStringList> m_unsavedModeWorkspaces;
    /// The assignments that the modes of the workspaces gave to the screens. The engine does not tell who made one.
    std::unordered_map<std::uint64_t, QHash<QString, PhosphorZones::AssignmentEntry>> m_givenModes;
    /// Workspaces that got their mode while no output was on. The next output gives the mode to the engine.
    std::unordered_map<std::uint64_t, ModeChange> m_waitingModes;
    /// The outputs and parts that "off" of the workspace turned off. The settings can turn one of them on again.
    std::unordered_map<std::uint64_t, QSet<QString>> m_givenOff;
    /// The output of each workspace while each output has workspaces of its own
    std::unordered_map<std::uint64_t, OutputId> m_outputOfWorkspace;
    /// The identifiers of the outputs that went off. The screen source and the name do not give them at the removal.
    std::unordered_map<std::uint64_t, QString> m_screensThatAreOff;
    std::unordered_set<std::uint64_t> m_outputsWithModes; ///< The outputs that were on when the modes were applied
    bool m_engineFileReload{true}; ///< See setEngineFileReloadEnabled()
    bool m_engineFileMessagesHeld{false}; ///< See setEngineFileMessagesHeld()
    PhosphorAnimation::QtQuickClockManager m_clockManager;
    /// The engine keeps a pointer to it, so it lives longer.
    std::unique_ptr<ShellCheatsheet> m_shellCheatsheet;
    std::unique_ptr<ShellMessage> m_shellMessage;
    std::unique_ptr<CompositorWorkspaceHost> m_workspaceHost; ///< Outlives m_runtime, which borrows it
    std::unique_ptr<PhosphorApps> m_hostApps; ///< Outlives m_runtime, which borrows it
    std::unique_ptr<PhosphorEngineRuntime::EngineRuntime> m_runtime;
    std::unique_ptr<PhosphorEngineRuntime::EnginePlacementTransport> m_transport;
    std::unique_ptr<PhosphorCompositor::DecorationManager> m_decorationManager;
    std::unique_ptr<PhosphorCompositor::PlacementDragTracker> m_dragTracker;
    std::unique_ptr<PhosphorCompositor::PlacementSnapAssistHandler> m_snapAssistHandler;
    std::unique_ptr<PhosphorCompositor::PlacementSnapHandler> m_snapHandler;
    std::unique_ptr<PhosphorCompositor::PlacementScreenChangeHandler> m_screenChangeHandler;
    std::unique_ptr<PhosphorCompositor::PlacementTilingHandler> m_tilingHandler;
    std::unique_ptr<PhosphorPlacementIpc::PlacementIpcHost> m_ipcHost;
    std::unique_ptr<MotionRuntime> m_motionRuntime;
    std::unique_ptr<AnimationPackController> m_animationController;
    std::unique_ptr<SurfaceDecorationController> m_surfaceController;
    std::unique_ptr<PointerTrailController> m_pointerController;

    // RuleEvaluators for Scope::Appearance, Scope::Verdict and Scope::Placement, plus the decoration-exclusion slice.
    // RuleSets are declared BEFORE their evaluators so destruction order stays valid.
    PhosphorRules::RuleSet m_ruleSet;
    PhosphorRules::RuleSet m_decorationExclusionRules;
    PhosphorRules::RuleEvaluator m_appearanceEvaluator;
    PhosphorRules::RuleEvaluator m_verdictEvaluator;
    PhosphorRules::RuleEvaluator m_openingEvaluator; ///< The scope in which the engine asks for a window that opens.
    PhosphorRules::RuleEvaluator m_decorationExclusionEvaluator;

    struct PreRuleLayerSnapshot
    {
        bool keepAbove = false; ///< The own layer of the window
        bool keepBelow = false;
        bool ruleAbove = false; ///< The layer that the rule gave it
        bool ruleBelow = false;
    };
    QHash<std::uint64_t, PreRuleLayerSnapshot> m_preRuleLayers;
    QSet<std::uint64_t> m_ruledBorders; ///< The views whose border comes from a rule or a command
    QHash<std::uint64_t, WindowProperties> m_windowProperties;
    ViewId m_lastFocusedView;
    bool m_applyingRuleState = false;
    bool m_running = false;

    std::optional<PhosphorEngine::ResizeSessionHandle> m_activeResizeSession;
    ViewId m_activeResizeView;
    OutputId m_activeResizeOutput; ///< The output of the layout that the resize changes
    /// The engine gave the window of the gesture a tile, and the plan left it out.
    bool m_gestureMissedTile = false;
    /// The window of such a gesture that unmapped. The next tab of its group takes the tile.
    ViewId m_unmappedWithMissedTile;
    QVector<PreResizeView> m_preResizeViews;
    /// The newest tile of each window or tab group that waits for the end of a resize on its output. The key is the
    /// view that the engine knows.
    QHash<std::uint64_t, SkippedTile> m_skippedTiles;
    QVector<PhosphorEngine::WindowFrameProposal> m_pendingInteractiveResizeFrames;
    QHash<QString, QRect> m_lastProposedResizeFrames;
    QSet<std::uint64_t> m_liveViews;
    std::uint64_t m_zoneFramesRequest = 0; ///< The last call of queueZoneFrames()
    QHash<std::uint64_t, QString> m_viewLastScreen;
    QSet<std::uint64_t> m_viewsWithoutScreen; ///< The windows that mapped while no output was on.
    QHash<std::uint64_t, RulePlace> m_waitingRules; ///< Windows whose rules still count at the first tile.
    QHash<std::uint64_t, QString> m_ruleScreens; ///< The screen of each window when its rules were asked last.
    struct ReportedFrame
    {
        /// The content geometry of the last frame that the engine got, see reportFrame().
        RectI content;
        /// The view was maximized or full screen in its last state report.
        bool fillsOutput = false;
    };
    QHash<std::uint64_t, ReportedFrame> m_reportedFrames;
    /// The effective minimum size (hints plus decoration insets) each live view had when the
    /// engines last heard of it, so reportMinSizeIfChanged sends only a real change.
    QHash<std::uint64_t, QSize> m_reportedMinSizes;
    QHash<std::uint64_t, QString> m_pendingEngineScreen;
    /// Monotonic placement-order counter per canonical group holder (raised on output/place-claiming user orders).
    QHash<std::uint64_t, std::uint64_t> m_placementOrderEpoch;
    /// Pending user output-move orders waiting for the current output settle (or held drag) to finish.
    QHash<std::uint64_t, PendingOutputMove> m_pendingOutputMoves;
    /// Pre-move engine screen for windows moved by a user action during settle while crossings are deferred.
    QHash<std::uint64_t, QString> m_userCrossedFromDuringSettle;
    /// Pre-move screen preserved for a drag that was held across settle completion and dropped afterwards.
    QHash<std::uint64_t, QString> m_pendingDropCrossings;
    struct ActiveUserOutputOrder
    {
        ViewId holder;
        std::optional<PendingOutputMove> previousPending;
        bool tracked = false;
    };
    QVector<ActiveUserOutputOrder> m_activeUserOutputOrders;
    ViewId m_floatTogglePendingMoveHolder;
    std::vector<ViewId> m_floatToggleShortcutPrevHolders;
    bool m_suppressUserOrderTracking = false;
    bool m_applyingSettleVerdicts = false;
    /// See stripCrops(). Without a value until it is asked.
    mutable std::optional<QHash<QString, StripCrop>> m_stripCrops;
    QSet<std::uint64_t> m_floatingViews;
    /// A float of the user, or its end, that the engine did not take. It counts for this workspace in this mode only.
    struct WantedFloat
    {
        WorkspaceId workspace;
        WorkspaceLayoutMode mode = WorkspaceLayoutMode::Default;
        bool isFloating = true;
    };
    struct RefusedFloat
    {
        /// The workspace in view. When the window does not show, the user means all of its workspaces.
        std::vector<WantedFloat> wanted;
        bool waits = false; ///< The window showed with another state since.
    };
    /// The engine keeps the place of these windows until their workspace shows.
    QHash<std::uint64_t, RefusedFloat> m_refusedFloats;
    /// These windows were minimized or fullscreen when another workspace showed. Their float is the one from before.
    QSet<std::uint64_t> m_floatsOfBefore;
    QSet<std::uint64_t> m_dialogFloats; ///< These windows float because they are dialogs
    bool m_reportsFloatsInView = false; ///< syncZoneFrames() tells the engines of the refused floats
    /// The windows that a tiling engine let go of a moment ago, until syncZoneFrames(). A float that the engines give
    /// one of them now is not of the user (ViewHot::floatsWithoutChoice).
    QSet<std::uint64_t> m_releasedTiles;
    /// These windows were in view, for example by a tag, when their workspace out of view got a layout.
    QSet<std::uint64_t> m_skippedHiddenTiles;
    /// Tabs that are not in the engines, each with the first tab of its group, which holds the tile.
    QHash<std::uint64_t, std::uint64_t> m_tileHolders;
    QSet<std::uint64_t> m_fullscreenViews;
    /// Views that are minimized. A view that leaves the set can need a place in a new engine.
    QSet<std::uint64_t> m_minimizedViews;
    /// Views that are maximized. A view that leaves the set takes the tile that the layout has for it now.
    QSet<std::uint64_t> m_maximizedViews;
    struct StripMaximize
    {
        ViewId view; ///< The window, or the tab that showed. Invalid when it left the state and no strip has heard it
        QString screenId; ///< The screen of the strip. Empty while no strip lays the window out
        bool operator==(const StripMaximize&) const = default;
    };
    /// The maximized columns, by their window or by the first tab of their group
    QHash<std::uint64_t, StripMaximize> m_maximizedByStrip;
    bool m_applyingStripMaximize = false; ///< The strip changes the state of a window now
    bool m_applyingEngineFloat = false;
    ViewId m_crossingFloat; ///< A float that goes to another screen now, and that no engine ends with that
    bool m_isDropEnding = false; ///< A float now comes from the drop of a window, and no user asked for it
    ViewId m_placedFloat; ///< When this window floats, it stays where it is, or it gets a place from the caller
    QHash<std::uint64_t, QRect> m_unmappedOwnFrames; ///< The own frames of tiles that unmapped, for their next map
    QSet<QString> m_recordsOfLastSession; ///< The windows of the session file whose record no new window has yet
    bool m_forgotClosedWindows = false;
    std::optional<bool> m_moveEndCancelled; ///< What the compositor says about the move that ends now
    MoveStart m_moveStart;
    QRectF m_dragFrame; ///< The frame of the window at the start of the drag
    QString m_dragId; ///< The name that the engine has for the window of the drag that runs, or empty
    QString m_usedRecord; ///< See dropUsedRecord()
    ViewId m_openingView; ///< The view whose map is in progress, so that its free size keeps its center.
    OpeningPlace* m_askedPlace = nullptr; ///< The answer that askForPlace() waits for now
    QHash<std::uint64_t, OpeningPlace> m_openingPlaces; ///< The places of windows that did not map yet
    std::uint64_t m_inFlightResizeTxId = 0;
    std::uint64_t m_lastResizeTxFrame = 0;
    std::uint64_t m_interactiveResizeTxCount = 0;

    // Touchpad gesture recognition and 1:1 scrolling strip pan state (workspace#130).
    enum class GesturePhase : std::uint8_t {
        Idle = 0,
        PendingSwipe = 1,
        Claimed = 2,
        Replayed = 3,
        Cancelled = 4,
    };
    struct BufferedSwipeUpdate
    {
        std::uint32_t timeMs = 0;
        double dx = 0.0;
        double dy = 0.0;
    };
    static constexpr std::size_t kMaxBufferedSwipeUpdates = 64;

    PhosphorEngine::TouchpadGestures::GestureStateMachine m_gestureMachine;
    std::optional<PhosphorEngine::TouchpadGestures::GestureConfig> m_pendingGestureConfig;
    GesturePhase m_gesturePhase = GesturePhase::Idle;
    PhosphorEngine::TouchpadGestures::GestureType m_gestureType = PhosphorEngine::TouchpadGestures::GestureType::Swipe;
    PhosphorEngine::TouchpadGestures::PlacementMode m_gestureMode =
        PhosphorEngine::TouchpadGestures::PlacementMode::None;
    OutputId m_gestureOutput;
    QString m_gestureScreenId;
    RectI m_gestureWorkArea;
    bool m_gestureStripVertical = false;
    bool m_gesturePanActive = false;
    bool m_gestureHasLastTime = false;
    std::uint32_t m_gestureLastTimeMs = 0;
    std::uint32_t m_pendingSwipeBeginTimeMs = 0;
    std::uint32_t m_pendingSwipeFingers = 0;
    std::vector<BufferedSwipeUpdate> m_bufferedSwipeUpdates;
    /// isViewManagedByPlacement() runs for each mapped view in each frame. These hold its strings, so a
    /// frame with the same ids allocates none. handleViewDestroyed() and handleOutputRemoved() erase them.
    mutable std::unordered_map<ViewId, ViewIdTexts> m_viewIdTexts;
    /// runningLayoutMode() of each workspace on each screen, for the frame path. Any change of the modes, the
    /// workspaces or the outputs clears it.
    mutable QHash<std::uint64_t, QHash<QString, WorkspaceLayoutMode>> m_layoutModes;
    mutable std::unordered_map<OutputId, IdText> m_outputNameTexts;
    /// From handleOutputAboutToBeRemoved() to handleOutputRemoved()
    QString m_leavingOutputName;
    mutable std::uint64_t m_idTextConversions = 0;
};

} // namespace Phosphor
