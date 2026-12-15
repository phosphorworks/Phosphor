// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Compositor.h>
#include <placement/PhosphorHost.h>

#include <PhosphorAnimation/QtQuickClockManager.h>
#include <PhosphorCompositor/DecorationManager.h>
#include <PhosphorCompositor/PlacementDragTracker.h>
#include <PhosphorCompositor/PlacementScreenChangeHandler.h>
#include <PhosphorCompositor/PlacementSnapAssistHandler.h>
#include <PhosphorCompositor/PlacementSnapHandler.h>
#include <PhosphorCompositor/PlacementTilingHandler.h>
#include <PhosphorEngine/InteractiveResize.h>
#include <PhosphorEngineRuntime/EnginePlacementTransport.h>
#include <PhosphorEngineRuntime/EngineRuntime.h>
#include <PhosphorPlacementDBus/PlacementDBusHost.h>

#include <QHash>
#include <QObject>
#include <QRect>
#include <QSet>
#include <QString>
#include <QVector>

#include <cstdint>
#include <memory>
#include <optional>

namespace Phosphor {

class GpuDevice;
class InProcessOverlayManager;
class PhosphorPhysicalScreenSource;
class PhosphorPanelSource;
class PhosphorVirtualDesktopBackend;
class Renderer;

/// Configuration for embedding EngineRuntime inside Phosphor.
struct PlacementControllerOptions
{
    /// Register org.phosphor_works.Placement on the session D-Bus in
    /// HostMode::InProcessCompositor. Disabled in headless unit tests so tests
    /// never touch the user's session bus.
    bool registerOnSessionBus = false;

    /// App directory name passed to PhosphorPaths::setAppDirectoryName when non-empty.
    QString appDirectoryName = QStringLiteral("phosphor");

    /// Optional shared GPU device and compositor renderer for in-process
    /// QQuickRenderControl overlays (workspace#6 Phase 7c). When both are set
    /// and enableInProcessOverlays is true, EngineRuntime overlays render
    /// directly as compositor scene nodes on the shared QRhi.
    GpuDevice* gpuDevice = nullptr;
    Renderer* renderer = nullptr;
    bool enableInProcessOverlays = true;
};

/**
 * @brief In-process placement composition root for Phosphor (workspace#6 Phase 6).
 *
 * Owns PhosphorHost (IHost), EngineRuntime (with native screen, workspace, and
 * shortcut backends), EnginePlacementTransport (zero-D-Bus-hop compositor
 * transport), PlacementDragTracker, and optional PlacementDBusHost.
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

    [[nodiscard]] InProcessOverlayManager* overlayManager() const noexcept
    {
        return m_overlayManager.get();
    }

    [[nodiscard]] std::uint64_t interactiveResizeTransactionsStarted() const noexcept
    {
        return m_interactiveResizeTxCount;
    }

    /// Resolve a stableId (or raw view stableId) to a live ViewId.
    [[nodiscard]] ViewId resolveViewByWindowId(const QString& windowId) const noexcept;

    /// Build the canonical WindowTracker / engine ID for @p id (lowercase appId|stableId).
    [[nodiscard]] QString canonicalIdForView(ViewId id) const;

    /// Apply a list of (windowId, QRect) updates in one atomic compositor LayoutTransaction.
    std::uint64_t applyAtomicLayout(const QVector<PhosphorEngine::WindowFrameProposal>& frames, bool resizing);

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
    void viewGeometryChanged(Phosphor::ViewId id);
    void viewMetadataChanged(Phosphor::ViewId id);
    void viewStateChanged(Phosphor::ViewId id);
    void workspaceChanged(Phosphor::WorkspaceId activeWorkspace);
    void workspacesUpdated();
    void outputAdded(Phosphor::OutputId id);
    void outputChanged(Phosphor::OutputId id);
    void outputRemoved(Phosphor::OutputId id);

private:
    static void cbOutputAdded(void* userData, OutputId id, const OutputHot& hot, const OutputCold& cold);
    static void cbOutputUpdated(void* userData, OutputId id, const OutputHot& hot, const OutputCold& cold);
    static void cbOutputAboutToBeRemoved(void* userData, OutputId id);
    static void cbOutputRemoved(void* userData, OutputId id);
    static void cbOutputWorkAreaChanged(void* userData, OutputId id, const OutputHot& hot, const OutputCold& cold);
    static void cbViewMapped(void* userData, ViewId id);
    static void cbViewUnmapped(void* userData, ViewId id);
    static void cbViewDestroyed(void* userData, ViewId id);
    static void cbViewGeometryChanged(void* userData, ViewId id, const RectI& geometry);
    static void cbViewFocusChanged(void* userData, ViewId id);
    static void cbViewMetadataChanged(void* userData, ViewId id);
    static void cbViewStateChanged(void* userData, ViewId id);
    static bool cbViewMoveResizeStarted(void* userData, ViewId id, bool isResize, std::uint32_t edges,
                                        const RectI& startGeometry);
    static void cbViewMoveResizeUpdated(void* userData, ViewId id, bool isResize, std::uint32_t edges, double pointerX,
                                        double pointerY, std::int32_t dxTotal, std::int32_t dyTotal);
    static void cbViewMoveResizeFinished(void* userData, ViewId id, bool isResize, bool cancelled);
    static void cbLayoutTransactionCompleted(void* userData, std::uint64_t txId, bool timedOut);
    static void cbFrameFinished(void* userData, std::uint64_t frameSequence);
    static void cbWorkspaceChanged(void* userData, WorkspaceId activeWorkspace);
    static void cbWorkspacesUpdated(void* userData);
    static void cbActivationRequested(void* userData, ViewId id, std::string_view appId);

    void handleOutputAdded(OutputId id, const OutputHot& hot, const OutputCold& cold);
    void handleOutputUpdated(OutputId id, const OutputHot& hot, const OutputCold& cold);
    void handleOutputAboutToBeRemoved(OutputId id);
    void handleOutputRemoved(OutputId id);
    void handleOutputWorkAreaChanged(OutputId id, const OutputHot& hot, const OutputCold& cold);
    void handleViewMapped(ViewId id);
    void handleViewUnmapped(ViewId id);
    void handleViewDestroyed(ViewId id);
    void handleViewGeometryChanged(ViewId id, const RectI& geometry);
    void handleViewFocusChanged(ViewId id);
    void handleViewMetadataChanged(ViewId id);
    void handleViewStateChanged(ViewId id);
    bool handleViewMoveResizeStarted(ViewId id, bool isResize, std::uint32_t edges, const RectI& startGeometry);
    void handleViewMoveResizeUpdated(ViewId id, bool isResize, std::uint32_t edges, double pointerX, double pointerY,
                                     std::int32_t dxTotal, std::int32_t dyTotal);
    void handleViewMoveResizeFinished(ViewId id, bool isResize, bool cancelled);
    void handleLayoutTransactionCompleted(std::uint64_t txId, bool timedOut);
    void handleFrameFinished(std::uint64_t frameSequence);
    [[nodiscard]] bool canDispatchInteractiveResizeTx(bool allowSupersedeOtherTx) const noexcept;
    void dispatchInteractiveResizeFrames(const QVector<PhosphorEngine::WindowFrameProposal>& frames);
    void handleWorkspaceChanged(WorkspaceId activeWorkspace);
    void handleWorkspacesUpdated();

    void connectRuntimeSignals();
    void syncInitialOutputsAndViews();
    void publishViewMetadata(ViewId id);
    [[nodiscard]] QString canonicalIdForView(const ViewCold& vc) const;
    [[nodiscard]] QString screenIdForView(ViewId id) const;
    [[nodiscard]] QString screenIdAtRect(const RectI& rect) const;
    [[nodiscard]] bool isManagedScreen(const QString& screenId) const;
    [[nodiscard]] QSize effectiveMinSizeForView(ViewId id) const;
    void recordEngineMoveTargets(const std::vector<LayoutTransactionTarget>& targets);
    void applyWindowGeometries(const PhosphorProtocol::WindowGeometryList& geometries, bool reapplyOnly = false);
    void applyEngineFloatingState(ViewId vid, bool isFloating);
    void handleWindowScreenCrossing(ViewId id, const QString& prevScreen, const QString& currentScreen);
    void syncLiveViewScreens();
    [[nodiscard]] static PhosphorEngine::ResizeEdges toResizeEdges(std::uint32_t xdgEdges) noexcept;

    Compositor* m_compositor = nullptr;
    PlacementControllerOptions m_options;
    PhosphorHost m_host;
    PhosphorPhysicalScreenSource* m_screenSource = nullptr;
    PhosphorPanelSource* m_panelSource = nullptr;
    PhosphorVirtualDesktopBackend* m_desktopBackend = nullptr;
    std::unique_ptr<InProcessOverlayManager> m_overlayManager;
    PhosphorAnimation::QtQuickClockManager m_clockManager;
    std::unique_ptr<PhosphorEngineRuntime::EngineRuntime> m_runtime;
    std::unique_ptr<PhosphorEngineRuntime::EnginePlacementTransport> m_transport;
    std::unique_ptr<PhosphorCompositor::DecorationManager> m_decorationManager;
    std::unique_ptr<PhosphorCompositor::PlacementDragTracker> m_dragTracker;
    std::unique_ptr<PhosphorCompositor::PlacementSnapAssistHandler> m_snapAssistHandler;
    std::unique_ptr<PhosphorCompositor::PlacementSnapHandler> m_snapHandler;
    std::unique_ptr<PhosphorCompositor::PlacementScreenChangeHandler> m_screenChangeHandler;
    std::unique_ptr<PhosphorCompositor::PlacementTilingHandler> m_tilingHandler;
    std::unique_ptr<PhosphorPlacementDBus::PlacementDBusHost> m_dbusHost;
    bool m_dbusRegistered = false;
    bool m_running = false;

    std::optional<PhosphorEngine::ResizeSessionHandle> m_activeResizeSession;
    ViewId m_activeResizeView;
    QVector<PhosphorEngine::WindowFrameProposal> m_preResizeFrames;
    QVector<PhosphorEngine::WindowFrameProposal> m_pendingInteractiveResizeFrames;
    QHash<QString, QRect> m_lastProposedResizeFrames;
    QSet<std::uint64_t> m_liveViews;
    QHash<std::uint64_t, QString> m_viewLastScreen;
    QHash<std::uint64_t, QString> m_pendingEngineScreen;
    QSet<std::uint64_t> m_floatingViews;
    QSet<std::uint64_t> m_fullscreenViews;
    bool m_applyingEngineFloat = false;
    std::uint64_t m_inFlightResizeTxId = 0;
    std::uint64_t m_lastResizeTxFrame = 0;
    std::uint64_t m_interactiveResizeTxCount = 0;
};

} // namespace Phosphor
