// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Compositor.h>
#include <core/Handle.h>
#include <gpu/GpuDevice.h>
#include <gpu/Renderer.h>
#include <placement/OverlayBackdrops.h>

#include <PhosphorEngineRuntime/ISurfacePresentationHost.h>
#include <PhosphorLayer/ILayerShellTransport.h>

#include <QAnimationDriver>
#include <QHash>
#include <QMargins>
#include <QObject>
#include <QPointer>
#include <QQuickRenderControl>
#include <QQuickWindow>
#include <QSize>
#include <QString>

#include <rhi/qrhi.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

class QQmlEngine;
class QThread;

namespace Phosphor {

class InProcessTransportHandle;
class InProcessThumbnailStore;

/**
 * @brief In-process overlay host bridging PhosphorLayer and EngineRuntime directly
 *        into Phosphor's scene tree, shared QRhi, and seat input (workspace#6 Phase 7c).
 *
 * Implements the contracts documented on PhosphorEngineRuntime::ISurfacePresentationHost:
 *  - Supplies QQuickRenderControl-backed offscreen QQuickWindows adopting GpuDevice::rhi()
 *    through QQuickGraphicsDevice::fromRhi() (zero extra Vulkan devices, zero dma-buf hops).
 *  - Renders dirty mapped overlays into per-window QRhiTextureRenderTargets during
 *    Renderer's pre-frame hook. Registers backing QRhiTextures on NodeKind::Overlay
 *    nodes, damages the compositor, and emits queued QQuickWindow::frameSwapped().
 *  - Draws the blur of the compositor behind each glass panel of an overlay (OverlayBackdrops).
 *  - Advances Qt Quick animations via an installed QAnimationDriver synchronized to the
 *    compositor's frame clock.
 *  - Routes pointer/wheel events into interactive overlays (Qt::WindowTransparentForInput
 *    cleared) and exclusive keyboard events into KeyboardInteractivity::Exclusive overlays
 *    while respecting session lock and global shortcuts.
 */
class InProcessOverlayManager final : public QObject
{
    Q_OBJECT

public:
    InProcessOverlayManager(Compositor* compositor, GpuDevice* gpuDevice, Renderer* renderer,
                            QObject* parent = nullptr);
    ~InProcessOverlayManager() override;

    InProcessOverlayManager(const InProcessOverlayManager&) = delete;
    InProcessOverlayManager& operator=(const InProcessOverlayManager&) = delete;

    /// Install hooks on Compositor, Renderer, and QAnimationDriver.
    void start();

    /// Invalidate all active render controls, tear down overlay scene nodes and
    /// GPU resources safely, and unhook Compositor and Renderer.
    void shutdown();

    /// Create an ILayerShellTransport adapter forwarding to this manager.
    [[nodiscard]] std::unique_ptr<PhosphorLayer::ILayerShellTransport> createTransport();

    /// Create an ISurfacePresentationHost adapter forwarding to this manager.
    [[nodiscard]] std::unique_ptr<PhosphorEngineRuntime::ISurfacePresentationHost> createPresentationHost();

    /// Recompute anchored overlay geometry when a compositor output changes.
    void onOutputChanged(OutputId outputId);
    void onOutputRemoved(OutputId outputId);

    /// Sync and render all dirty visible overlays (invoked from Renderer's pre-frame hook
    /// and callable directly in unit tests).
    void renderPendingOverlays(std::uint32_t timestampMs);

    /// Diagnostics for tests and telemetry.
    [[nodiscard]] std::size_t overlayWindowCount() const noexcept
    {
        return m_entries.size();
    }
    [[nodiscard]] std::uint64_t presentedOverlayFrameCount() const noexcept
    {
        return m_presentedOverlayFrames;
    }
    [[nodiscard]] bool hasExclusiveKeyboardOverlay() const noexcept;
    [[nodiscard]] QQuickWindow* exclusiveKeyboardWindow() const noexcept;
    [[nodiscard]] NodeId sceneNodeForWindow(const QQuickWindow* win) const noexcept;
    [[nodiscard]] RectI globalGeometryForWindow(const QQuickWindow* win) const noexcept;
    /// The blur nodes of the panels of @p win. A node that no panel uses is not enabled.
    [[nodiscard]] std::vector<NodeId> backdropNodesForWindow(const QQuickWindow* win) const;
    [[nodiscard]] bool isGpuMode() const noexcept
    {
        return m_gpuDevice != nullptr && m_gpuDevice->isValid() && m_renderer != nullptr && m_renderer->isInitialized();
    }

    // ── Called by TransportAdapter / InProcessTransportHandle ────────────
    [[nodiscard]] QQuickWindow* createOverlayWindow(const PhosphorLayer::WindowCreateArgs& args);
    [[nodiscard]] std::unique_ptr<PhosphorLayer::ITransportHandle>
    attachOverlayWindow(QQuickWindow* win, const PhosphorLayer::TransportAttachArgs& args);
    void detachOverlayHandle(InProcessTransportHandle* handle);

    void setHandleMargins(InProcessTransportHandle* handle, QMargins margins);
    void setHandleLayer(InProcessTransportHandle* handle, PhosphorLayer::Layer layer);
    void setHandleExclusiveZone(InProcessTransportHandle* handle, int zone);
    void setHandleKeyboardInteractivity(InProcessTransportHandle* handle,
                                        PhosphorLayer::KeyboardInteractivity keyboard);
    void setHandleAnchors(InProcessTransportHandle* handle, PhosphorLayer::Anchors anchors);
    void setHandleDesiredSize(InProcessTransportHandle* handle, QSize size);
    [[nodiscard]] bool isHandleConfigured(const InProcessTransportHandle* handle) const noexcept;
    [[nodiscard]] QSize handleConfiguredSize(const InProcessTransportHandle* handle) const noexcept;

    // ── Called by PresentationAdapter ────────────────────────────────────
    [[nodiscard]] PhosphorEngineRuntime::ISurfacePresentationHost::RenderBackend presentationRenderBackend() const;
    void configureOverlayQmlEngine(QQmlEngine& engine);
    [[nodiscard]] bool
    importThumbnailTexture(const QString& compositorHandle, QRhiTexture* texture,
                           const PhosphorEngineRuntime::ISurfacePresentationHost::RevealThumbnail& reveal,
                           QRect source = {});
    /// The URL of a new picture of the frame of @p view, or an empty string. Each call makes a different URL.
    [[nodiscard]] QString captureViewPicture(ViewId view);
    void dropViewPicture(ViewId view);
    [[nodiscard]] QString thumbnailUrlFor(const QString& compositorHandle) const;
    void clearThumbnails();

Q_SIGNALS:
    /// A frame starts. A slot can change the windows and their items before the host renders them.
    void frameStarting();
    /// The GPU device goes away. A slot closes the windows that hold pictures of it.
    void deviceResetting();

private:
    class OverlayAnimationDriver final : public QAnimationDriver
    {
    public:
        explicit OverlayAnimationDriver(QObject* parent = nullptr)
            : QAnimationDriver(parent)
        {
        }

        void advanceTo(std::uint32_t timestampMs);
        void resetClock() noexcept
        {
            m_hasBase = false;
            m_lastTimestampMs = 0;
            m_elapsedMs = 0;
        }

        /// The time since start(). Qt adds it to the time at which it started
        /// the driver.
        qint64 elapsed() const override
        {
            return m_elapsedMs;
        }

    protected:
        void start() override
        {
            resetClock();
            QAnimationDriver::start();
        }

    private:
        qint64 m_elapsedMs = 0;
        std::uint32_t m_lastTimestampMs = 0;
        bool m_hasBase = false;
    };

    struct OverlayEntry
    {
        std::uint64_t id = 0;
        QPointer<QQuickWindow> window;
        QPointer<QQuickRenderControl> renderControl;

        // Declared in reverse destruction order: renderTarget destroys before
        // renderPassDesc, depthStencil, and colorTexture.
        std::unique_ptr<QRhiTexture> colorTexture;
        std::unique_ptr<QRhiRenderBuffer> depthStencil;
        std::unique_ptr<QRhiRenderPassDescriptor> renderPassDesc;
        std::unique_ptr<QRhiTextureRenderTarget> renderTarget;
        QSize pixelSize;
        double renderTargetDpr = 1.0;
        double reportedDpr = 0.0; ///< The scale that the items of the window know.
        double dpr = 1.0;

        QString screenName;
        OutputId outputId;
        PhosphorLayer::Layer layer = PhosphorLayer::Layer::Overlay;
        PhosphorLayer::Anchors anchors = PhosphorLayer::AnchorNone;
        QMargins margins;
        int exclusiveZone = -1;
        PhosphorLayer::KeyboardInteractivity keyboard = PhosphorLayer::KeyboardInteractivity::None;
        QSize desiredSize;
        QString scope;

        NodeId sceneNode;
        OverlayBackdrops backdrops;
        std::uint64_t externalTextureId = 0;
        RectI globalGeometry;
        std::uint64_t attachOrder = 0;
        InProcessTransportHandle* activeHandle = nullptr;

        bool attached = false;
        bool configured = false;
        /// Whether the window is visible, from its own signal. ~QWindow hides the window, and nothing may use it as a
        /// QQuickWindow then.
        bool visible = false;
        bool renderControlInitialized = false;
        bool dirty = true;
        bool hasPresentedFrame = false;
        bool inGeometrySync = false;
    };

    static void cbPreFrame(void* userData, std::uint32_t timestampMs);
    static void cbBeforeDeviceReset(void* userData);
    static void cbAfterDeviceReset(void* userData, bool recovered);
    static bool cbPointerMotion(void* userData, std::uint32_t timeMs, double globalX, double globalY);
    static void cbPointerLeave(void* userData);
    static bool cbPointerButton(void* userData, std::uint32_t timeMs, std::uint32_t button, bool pressed,
                                double globalX, double globalY);
    static bool cbPointerAxis(void* userData, std::uint32_t timeMs, std::uint32_t axis, double value, double globalX,
                              double globalY);
    static bool cbHasExclusiveKeyboard(void* userData);
    static bool cbKey(void* userData, std::uint32_t timeMs, std::uint32_t evdevKeycode, std::uint32_t keysym,
                      std::uint32_t mods, std::string_view utf8Text, bool pressed);

    [[nodiscard]] OverlayEntry* findEntry(const QQuickWindow* win) noexcept;
    [[nodiscard]] const OverlayEntry* findEntry(const QQuickWindow* win) const noexcept;
    [[nodiscard]] OverlayEntry* findEntryById(std::uint64_t entryId) noexcept;
    [[nodiscard]] OverlayEntry* findEntryByHandle(const InProcessTransportHandle* handle) noexcept;
    [[nodiscard]] const OverlayEntry* findEntryByHandle(const InProcessTransportHandle* handle) const noexcept;

    [[nodiscard]] OutputId resolveOutputForEntry(const OverlayEntry& entry) const noexcept;
    void recomputeEntryGeometry(OverlayEntry& entry);
    /// Renders each overlay again when the settings of the blur changed.
    void syncBackdropBlur();
    void releaseEntryGpuResources(OverlayEntry& entry);
    void onBeforeDeviceReset();
    void onAfterDeviceReset(bool recovered);
    void retireThumbnailTexture(std::unique_ptr<QRhiTexture> texture);
    [[nodiscard]] bool ensureEntryRenderTarget(OverlayEntry& entry, const QSize& desiredPixelSize);
    void onWindowVisibilityChanged(std::uint64_t entryId, bool visible);
    void onWindowDestroyed(std::uint64_t entryId);
    void syncExclusiveKeyboardTarget();

    [[nodiscard]] OverlayEntry* hitTestInteractiveOverlay(double globalX, double globalY) noexcept;
    [[nodiscard]] OverlayEntry* exclusiveKeyboardEntry() noexcept;
    [[nodiscard]] const OverlayEntry* exclusiveKeyboardEntry() const noexcept;
    void sendLeaveToHoveredOverlay();
    [[nodiscard]] Qt::KeyboardModifiers currentQtModifiers() const noexcept;

    bool handlePointerMotion(std::uint32_t timeMs, double globalX, double globalY);
    void handlePointerLeave();
    bool handlePointerButton(std::uint32_t timeMs, std::uint32_t button, bool pressed, double globalX, double globalY);
    bool handlePointerAxis(std::uint32_t timeMs, std::uint32_t axis, double value, double globalX, double globalY);
    bool handleKey(std::uint32_t timeMs, std::uint32_t evdevKeycode, std::uint32_t keysym, std::uint32_t mods,
                   std::string_view utf8Text, bool pressed);

    struct ThumbnailRetireContext
    {
        std::mutex mutex;
        InProcessOverlayManager* manager = nullptr;
        QThread* mainThread = nullptr;
        /// The pictures that still exist. A closed window keeps its own until the event loop deletes it, and the image
        /// cache of QML can keep some too.
        std::vector<QRhiTexture*> pictures;
    };
    /// Frees the GPU memory of each picture while its device still exists. The objects stay, empty.
    void releasePictures();

    /// Gives the fonts and the text size of the compositor to Phosphor.Design in each
    /// overlay engine. It runs on every frame tick and does work only after a change. The compositor
    /// damages the outputs then, so a change always has a frame.
    void syncOverlayFonts();

    /// Metrics of Phosphor.Design, one for each overlay engine, and the settings that they have.
    std::vector<QPointer<QObject>> m_fontMetrics;
    std::size_t m_fontsSyncedTo = 0;
    std::string m_interfaceFontSource;
    std::string m_fixedWidthFontSource;
    float m_textScaleSource = 1.0f;

    Compositor* m_compositor = nullptr;
    GpuDevice* m_gpuDevice = nullptr;
    Renderer* m_renderer = nullptr;
    std::unique_ptr<OverlayAnimationDriver> m_animDriver;
    std::shared_ptr<InProcessThumbnailStore> m_thumbnailStore;
    std::shared_ptr<ThumbnailRetireContext> m_retireCtx;

    std::vector<std::unique_ptr<OverlayEntry>> m_entries;
    BlurParams m_backdropBlur; ///< The blur of the last frame
    /// A QWindow, because it also gets its leave event when ~QWindow hides it.
    QPointer<QWindow> m_hoveredWindow;
    QPointer<QQuickWindow> m_grabbedWindow;
    std::uint64_t m_hoveredEntryId = 0;
    std::uint64_t m_grabbedEntryId = 0;
    std::uint64_t m_exclusiveEntryId = 0;
    Qt::MouseButtons m_pressedButtons = Qt::NoButton;

    std::uint64_t m_nextEntryId = 1;
    std::uint64_t m_nextAttachOrder = 1;
    std::uint64_t m_presentedOverlayFrames = 0;
    bool m_started = false;
    bool m_shuttingDown = false;
    bool m_inPreFrame = false;
    bool m_animDriverInstalled = false;
};

} // namespace Phosphor
