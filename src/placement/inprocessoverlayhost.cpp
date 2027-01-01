// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <placement/InProcessOverlayHost.h>
#include <placement/OverlayPalette.h>

#include <QCoreApplication>
#include <QEnterEvent>
#include <QEvent>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QLoggingCategory>
#include <QMetaObject>
#include <QMouseEvent>
#include <QQmlEngine>
#include <QQuickGraphicsConfiguration>
#include <QQuickGraphicsDevice>
#include <QQuickImageProvider>
#include <QQuickRenderTarget>
#include <QSGTexture>
#include <QScreen>
#include <QThread>
#include <QUrl>
#include <QWheelEvent>

#include <linux/input-event-codes.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <algorithm>
#include <cmath>
#include <utility>

namespace Phosphor {

namespace {

Q_LOGGING_CATEGORY(lcPhosphorOverlays, "phosphor.overlays")

constexpr int kMaxOverlayDimensionPx = 8192;
constexpr char kThumbnailProviderId[] = "phosphor-inproc-thumb";

[[nodiscard]] std::uint32_t toCompositorLayer(PhosphorLayer::Layer layer) noexcept
{
    switch (layer) {
    case PhosphorLayer::Layer::Background:
        return 0;
    case PhosphorLayer::Layer::Bottom:
        return 1;
    case PhosphorLayer::Layer::Top:
        return 2;
    case PhosphorLayer::Layer::Overlay:
    default:
        return 3;
    }
}

[[nodiscard]] int layerRank(PhosphorLayer::Layer layer) noexcept
{
    return static_cast<int>(toCompositorLayer(layer));
}

[[nodiscard]] Qt::MouseButton evdevButtonToQt(std::uint32_t button) noexcept
{
    switch (button) {
    case BTN_LEFT:
        return Qt::LeftButton;
    case BTN_RIGHT:
        return Qt::RightButton;
    case BTN_MIDDLE:
        return Qt::MiddleButton;
    case BTN_SIDE:
        return Qt::BackButton;
    case BTN_EXTRA:
        return Qt::ForwardButton;
    default:
        return Qt::NoButton;
    }
}

[[nodiscard]] Qt::KeyboardModifiers modMaskToQt(std::uint32_t mods) noexcept
{
    Qt::KeyboardModifiers out = Qt::NoModifier;
    if ((mods & ModShift) != 0) {
        out |= Qt::ShiftModifier;
    }
    if ((mods & ModCtrl) != 0) {
        out |= Qt::ControlModifier;
    }
    if ((mods & ModAlt) != 0) {
        out |= Qt::AltModifier;
    }
    if ((mods & ModSuper) != 0) {
        out |= Qt::MetaModifier;
    }
    return out;
}

[[nodiscard]] int xkbKeysymToQtKey(std::uint32_t keysym) noexcept
{
    if (keysym >= 0x20u && keysym <= 0x7eu) {
        if (keysym >= 'a' && keysym <= 'z') {
            return static_cast<int>(keysym - 'a' + 'A');
        }
        return static_cast<int>(keysym);
    }
    if (keysym >= XKB_KEY_F1 && keysym <= XKB_KEY_F35) {
        return Qt::Key_F1 + static_cast<int>(keysym - XKB_KEY_F1);
    }
    if (keysym >= XKB_KEY_KP_0 && keysym <= XKB_KEY_KP_9) {
        return Qt::Key_0 + static_cast<int>(keysym - XKB_KEY_KP_0);
    }
    switch (keysym) {
    case XKB_KEY_BackSpace:
        return Qt::Key_Backspace;
    case XKB_KEY_Tab:
    case XKB_KEY_KP_Tab:
        return Qt::Key_Tab;
    case XKB_KEY_ISO_Left_Tab:
        return Qt::Key_Backtab;
    case XKB_KEY_Return:
        return Qt::Key_Return;
    case XKB_KEY_KP_Enter:
        return Qt::Key_Enter;
    case XKB_KEY_Escape:
        return Qt::Key_Escape;
    case XKB_KEY_Delete:
    case XKB_KEY_KP_Delete:
        return Qt::Key_Delete;
    case XKB_KEY_Insert:
    case XKB_KEY_KP_Insert:
        return Qt::Key_Insert;
    case XKB_KEY_Home:
    case XKB_KEY_KP_Home:
        return Qt::Key_Home;
    case XKB_KEY_End:
    case XKB_KEY_KP_End:
        return Qt::Key_End;
    case XKB_KEY_Left:
    case XKB_KEY_KP_Left:
        return Qt::Key_Left;
    case XKB_KEY_Up:
    case XKB_KEY_KP_Up:
        return Qt::Key_Up;
    case XKB_KEY_Right:
    case XKB_KEY_KP_Right:
        return Qt::Key_Right;
    case XKB_KEY_Down:
    case XKB_KEY_KP_Down:
        return Qt::Key_Down;
    case XKB_KEY_Page_Up:
    case XKB_KEY_KP_Page_Up:
        return Qt::Key_PageUp;
    case XKB_KEY_Page_Down:
    case XKB_KEY_KP_Page_Down:
        return Qt::Key_PageDown;
    case XKB_KEY_KP_Space:
        return Qt::Key_Space;
    case XKB_KEY_KP_Add:
        return Qt::Key_Plus;
    case XKB_KEY_KP_Subtract:
        return Qt::Key_Minus;
    case XKB_KEY_KP_Multiply:
        return Qt::Key_Asterisk;
    case XKB_KEY_KP_Divide:
        return Qt::Key_Slash;
    case XKB_KEY_KP_Decimal:
        return Qt::Key_Period;
    case XKB_KEY_Shift_L:
    case XKB_KEY_Shift_R:
        return Qt::Key_Shift;
    case XKB_KEY_Control_L:
    case XKB_KEY_Control_R:
        return Qt::Key_Control;
    case XKB_KEY_Alt_L:
    case XKB_KEY_Alt_R:
        return Qt::Key_Alt;
    case XKB_KEY_Super_L:
    case XKB_KEY_Super_R:
    case XKB_KEY_Meta_L:
    case XKB_KEY_Meta_R:
        return Qt::Key_Meta;
    case XKB_KEY_Caps_Lock:
        return Qt::Key_CapsLock;
    default:
        return Qt::Key_unknown;
    }
}

[[nodiscard]] QString utf8ToQString(std::string_view sv)
{
    return QString::fromUtf8(sv.data(), static_cast<qsizetype>(sv.size()));
}

} // namespace

// ── InProcessThumbnailStore & Image Provider ─────────────────────────────────

class InProcessThumbnailStore
{
public:
    struct Record
    {
        std::shared_ptr<QRhiTexture> texture;
        QString url;
    };

    void store(const QString& handle, std::shared_ptr<QRhiTexture> tex, const QString& url)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_records.insert(handle, Record{std::move(tex), url});
    }

    [[nodiscard]] QString urlFor(const QString& handle) const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = m_records.constFind(handle);
        return (it != m_records.constEnd()) ? it->url : QString{};
    }

    [[nodiscard]] std::shared_ptr<QRhiTexture> textureFor(const QString& handle) const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = m_records.constFind(handle);
        return (it != m_records.constEnd()) ? it->texture : nullptr;
    }

    void remove(const QString& handle)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_records.remove(handle);
    }

    void clear()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_records.clear();
    }

    [[nodiscard]] std::uint64_t nextRevision()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return ++m_revision;
    }

private:
    mutable std::mutex m_mutex;
    QHash<QString, Record> m_records;
    std::uint64_t m_revision = 0;
};

namespace {

class BorrowedRhiSGTexture final : public QSGTexture
{
public:
    explicit BorrowedRhiSGTexture(std::shared_ptr<QRhiTexture> texture)
        : m_texture(std::move(texture))
    {
    }

    qint64 comparisonKey() const override
    {
        return reinterpret_cast<qint64>(m_texture.get());
    }

    QRhiTexture* rhiTexture() const override
    {
        return m_texture.get();
    }

    QSize textureSize() const override
    {
        return m_texture ? m_texture->pixelSize() : QSize{};
    }

    bool hasAlphaChannel() const override
    {
        return true;
    }

    bool hasMipmaps() const override
    {
        return m_texture && m_texture->flags().testFlag(QRhiTexture::MipMapped);
    }

private:
    std::shared_ptr<QRhiTexture> m_texture;
};

class RhiTextureFactory final : public QQuickTextureFactory
{
public:
    explicit RhiTextureFactory(std::shared_ptr<QRhiTexture> texture)
        : m_texture(std::move(texture))
    {
    }

    QSGTexture* createTexture(QQuickWindow* window) const override
    {
        // The picture is empty when its device is gone (releasePictures).
        if (!window || !m_texture || m_texture->nativeTexture().object == 0) {
            return nullptr;
        }
        return new BorrowedRhiSGTexture(m_texture);
    }

    QSize textureSize() const override
    {
        return m_texture ? m_texture->pixelSize() : QSize{};
    }

    int textureByteCount() const override
    {
        if (!m_texture) {
            return 0;
        }
        const QSize sz = m_texture->pixelSize();
        return sz.width() * sz.height() * 4;
    }

private:
    std::shared_ptr<QRhiTexture> m_texture;
};

class InProcessThumbnailProvider final : public QQuickImageProvider
{
public:
    explicit InProcessThumbnailProvider(std::shared_ptr<InProcessThumbnailStore> store)
        : QQuickImageProvider(QQmlImageProviderBase::Texture)
        , m_store(std::move(store))
    {
    }

    QQuickTextureFactory* requestTexture(const QString& id, QSize* size, const QSize& /*requestedSize*/) override
    {
        if (!m_store) {
            return nullptr;
        }
        const qsizetype qpos = id.indexOf(QLatin1Char('?'));
        const QString encodedHandle = (qpos >= 0) ? id.left(qpos) : id;
        const QString handle = QUrl::fromPercentEncoding(encodedHandle.toUtf8());
        auto tex = m_store->textureFor(handle);
        if (!tex) {
            return nullptr;
        }
        if (size) {
            *size = tex->pixelSize();
        }
        return new RhiTextureFactory(std::move(tex));
    }

private:
    std::shared_ptr<InProcessThumbnailStore> m_store;
};

} // namespace

// ── InProcessTransportHandle ─────────────────────────────────────────────────

class InProcessTransportHandle final : public PhosphorLayer::ITransportHandle
{
public:
    InProcessTransportHandle(InProcessOverlayManager* manager, QQuickWindow* win)
        : m_manager(manager)
        , m_window(win)
    {
    }

    ~InProcessTransportHandle() override
    {
        if (m_manager) {
            m_manager->detachOverlayHandle(this);
        }
    }

    QQuickWindow* window() const override
    {
        return m_window.data();
    }

    bool isConfigured() const override
    {
        return m_manager ? m_manager->isHandleConfigured(this) : false;
    }

    void setMargins(QMargins m) override
    {
        if (m_manager) {
            m_manager->setHandleMargins(this, m);
        }
    }

    void setLayer(PhosphorLayer::Layer l) override
    {
        if (m_manager) {
            m_manager->setHandleLayer(this, l);
        }
    }

    void setExclusiveZone(int z) override
    {
        if (m_manager) {
            m_manager->setHandleExclusiveZone(this, z);
        }
    }

    void setKeyboardInteractivity(PhosphorLayer::KeyboardInteractivity k) override
    {
        if (m_manager) {
            m_manager->setHandleKeyboardInteractivity(this, k);
        }
    }

    void setAnchors(PhosphorLayer::Anchors a) override
    {
        if (m_manager) {
            m_manager->setHandleAnchors(this, a);
        }
    }

    void setDesiredSize(QSize size) override
    {
        if (m_manager) {
            m_manager->setHandleDesiredSize(this, size);
        }
    }

    QSize configuredSize() const override
    {
        return m_manager ? m_manager->handleConfiguredSize(this) : QSize{};
    }

private:
    QPointer<InProcessOverlayManager> m_manager;
    QPointer<QQuickWindow> m_window;
};

// ── Transport & Presentation Adapters ────────────────────────────────────────

namespace {

class InProcessTransportAdapter final : public PhosphorLayer::ILayerShellTransport
{
public:
    explicit InProcessTransportAdapter(InProcessOverlayManager* manager)
        : m_manager(manager)
    {
    }

    bool isSupported() const override
    {
        return m_manager != nullptr;
    }

    bool providesWindows() const override
    {
        return true;
    }

    QQuickWindow* createWindow(const PhosphorLayer::WindowCreateArgs& args) override
    {
        return m_manager ? m_manager->createOverlayWindow(args) : nullptr;
    }

    std::unique_ptr<PhosphorLayer::ITransportHandle> attach(QQuickWindow* win,
                                                            const PhosphorLayer::TransportAttachArgs& args) override
    {
        return m_manager ? m_manager->attachOverlayWindow(win, args) : nullptr;
    }

    CompositorLostCookie addCompositorLostCallback(CompositorLostCallback cb) override
    {
        if (!cb) {
            return 0;
        }
        return ++m_nextCookie;
    }

    void removeCompositorLostCallback(CompositorLostCookie /*cookie*/) override
    {
    }

private:
    QPointer<InProcessOverlayManager> m_manager;
    CompositorLostCookie m_nextCookie = 0;
};

class InProcessPresentationAdapter final : public PhosphorEngineRuntime::ISurfacePresentationHost
{
public:
    explicit InProcessPresentationAdapter(InProcessOverlayManager* manager)
        : m_manager(manager)
    {
    }

    RenderBackend renderBackend() const override
    {
        return m_manager ? m_manager->presentationRenderBackend() : RenderBackend{};
    }

    void configureQmlEngine(QQmlEngine& engine) override
    {
        if (m_manager) {
            m_manager->configureOverlayQmlEngine(engine);
        }
    }

    bool importThumbnail(const QString& /*compositorHandle*/,
                         const PhosphorEngineRuntime::DmabufThumbnailDesc& /*desc*/,
                         RevealThumbnail /*reveal*/) override
    {
        return false;
    }

    bool importThumbnailTexture(const QString& compositorHandle, QRhiTexture* texture, RevealThumbnail reveal) override
    {
        return m_manager ? m_manager->importThumbnailTexture(compositorHandle, texture, reveal) : false;
    }

    QString thumbnailUrlFor(const QString& compositorHandle) const override
    {
        return m_manager ? m_manager->thumbnailUrlFor(compositorHandle) : QString{};
    }

    void clearThumbnails() override
    {
        if (m_manager) {
            m_manager->clearThumbnails();
        }
    }

private:
    QPointer<InProcessOverlayManager> m_manager;
};

} // namespace

// ── OverlayAnimationDriver ───────────────────────────────────────────────────

void InProcessOverlayManager::OverlayAnimationDriver::advanceTo(std::uint32_t timestampMs)
{
    if (!m_hasBase) {
        m_hasBase = true;
        m_lastTimestampMs = timestampMs;
    } else {
        const std::int32_t signedDelta = static_cast<std::int32_t>(timestampMs - m_lastTimestampMs);
        if (signedDelta > 0) {
            m_elapsedMs += static_cast<qint64>(std::min<std::int32_t>(signedDelta, 100));
            m_lastTimestampMs = timestampMs;
        }
    }
    if (isRunning()) {
        advance();
    }
}

// ── InProcessOverlayManager ──────────────────────────────────────────────────

InProcessOverlayManager::InProcessOverlayManager(Compositor* compositor, GpuDevice* gpuDevice, Renderer* renderer,
                                                 QObject* parent)
    : QObject(parent)
    , m_compositor(compositor)
    , m_gpuDevice(gpuDevice)
    , m_renderer(renderer)
    , m_animDriver(std::make_unique<OverlayAnimationDriver>(this))
    , m_thumbnailStore(std::make_shared<InProcessThumbnailStore>())
    , m_retireCtx(std::make_shared<ThumbnailRetireContext>())
{
    m_retireCtx->manager = this;
    m_retireCtx->mainThread = thread();
}

InProcessOverlayManager::~InProcessOverlayManager()
{
    shutdown();
}

void InProcessOverlayManager::start()
{
    if (m_started) {
        return;
    }
    m_shuttingDown = false;
    m_started = true;

    if (m_gpuDevice && m_gpuDevice->isValid()) {
        const auto targetApi = m_gpuDevice->isVulkan() ? QSGRendererInterface::Vulkan : QSGRendererInterface::Null;
        if (QQuickWindow::graphicsApi() != targetApi) {
            QQuickWindow::setGraphicsApi(targetApi);
        }
    }

    if (m_animDriver && !m_animDriverInstalled) {
        m_animDriver->resetClock();
        m_animDriver->install();
        m_animDriverInstalled = true;
    }

    if (m_renderer) {
        m_renderer->setPreFrameCallback(&InProcessOverlayManager::cbPreFrame, this);
        m_renderer->setDeviceResetCallbacks(&InProcessOverlayManager::cbBeforeDeviceReset,
                                            &InProcessOverlayManager::cbAfterDeviceReset, this);
    }

    if (m_compositor) {
        m_compositor->setOverlayInputHooks(OverlayInputHooks{
            .userData = this,
            .onPointerMotion = &InProcessOverlayManager::cbPointerMotion,
            .onPointerLeave = &InProcessOverlayManager::cbPointerLeave,
            .onPointerButton = &InProcessOverlayManager::cbPointerButton,
            .onPointerAxis = &InProcessOverlayManager::cbPointerAxis,
            .hasExclusiveKeyboard = &InProcessOverlayManager::cbHasExclusiveKeyboard,
            .onKey = &InProcessOverlayManager::cbKey,
        });
    }
}

void InProcessOverlayManager::shutdown()
{
    if (m_shuttingDown) {
        return;
    }
    m_shuttingDown = true;
    m_started = false;

    if (m_compositor) {
        m_compositor->setOverlayInputHooks(OverlayInputHooks{});
    }
    if (m_renderer) {
        m_renderer->setPreFrameCallback(nullptr, nullptr);
        m_renderer->setDeviceResetCallbacks(nullptr, nullptr, nullptr);
    }

    if (m_gpuDevice && m_gpuDevice->isValid() && m_gpuDevice->rhi()) {
        m_gpuDevice->rhi()->finish();
    }

    m_hoveredWindow.clear();
    m_grabbedWindow.clear();
    m_hoveredEntryId = 0;
    m_grabbedEntryId = 0;
    m_exclusiveEntryId = 0;
    m_pressedButtons = Qt::NoButton;

    for (auto& entryPtr : m_entries) {
        if (!entryPtr) {
            continue;
        }
        OverlayEntry& e = *entryPtr;
        e.activeHandle = nullptr;
        if (e.window) {
            e.window->setRenderTarget(QQuickRenderTarget{});
        }
        if (e.renderControlInitialized && e.renderControl) {
            e.renderControl->invalidate();
            e.renderControlInitialized = false;
        }
        if (e.window) {
            e.window->setGraphicsDevice(QQuickGraphicsDevice{});
            e.window->setVulkanInstance(nullptr);
        }
        releaseEntryGpuResources(e);
        if (m_renderer && e.externalTextureId != 0) {
            m_renderer->unregisterExternalTexture(e.externalTextureId);
            e.externalTextureId = 0;
        }
        if (m_compositor && e.sceneNode.isValid()) {
            if (!e.globalGeometry.isEmpty()) {
                m_compositor->damageGlobalRect(e.globalGeometry);
            }
            e.backdrops.destroy(m_compositor->scene());
            m_compositor->scene().destroyNode(e.sceneNode);
            e.sceneNode = {};
        }
    }
    m_entries.clear();

    if (m_thumbnailStore) {
        m_thumbnailStore->clear();
    }
    if (m_retireCtx) {
        std::lock_guard<std::mutex> lock(m_retireCtx->mutex);
        m_retireCtx->manager = nullptr;
    }
    QCoreApplication::sendPostedEvents(this, QEvent::MetaCall);

    if (m_animDriver && m_animDriverInstalled) {
        m_animDriver->uninstall();
        m_animDriverInstalled = false;
    }

    if (m_compositor) {
        m_compositor->refreshKeyboardFocus();
    }
}

std::unique_ptr<PhosphorLayer::ILayerShellTransport> InProcessOverlayManager::createTransport()
{
    return std::make_unique<InProcessTransportAdapter>(this);
}

std::unique_ptr<PhosphorEngineRuntime::ISurfacePresentationHost> InProcessOverlayManager::createPresentationHost()
{
    return std::make_unique<InProcessPresentationAdapter>(this);
}

// ── Static Callbacks ─────────────────────────────────────────────────────────

void InProcessOverlayManager::cbPreFrame(void* userData, std::uint32_t timestampMs)
{
    if (auto* self = static_cast<InProcessOverlayManager*>(userData)) {
        self->renderPendingOverlays(timestampMs);
    }
}

void InProcessOverlayManager::cbBeforeDeviceReset(void* userData)
{
    if (auto* self = static_cast<InProcessOverlayManager*>(userData)) {
        self->onBeforeDeviceReset();
    }
}

void InProcessOverlayManager::cbAfterDeviceReset(void* userData, bool recovered)
{
    if (auto* self = static_cast<InProcessOverlayManager*>(userData)) {
        self->onAfterDeviceReset(recovered);
    }
}

void InProcessOverlayManager::onBeforeDeviceReset()
{
    if (m_shuttingDown) {
        return;
    }
    Q_EMIT deviceResetting();
    if (m_gpuDevice && m_gpuDevice->isValid() && m_gpuDevice->rhi()) {
        m_gpuDevice->rhi()->finish();
    }
    for (auto& entryPtr : m_entries) {
        if (!entryPtr) {
            continue;
        }
        OverlayEntry& e = *entryPtr;
        if (e.window) {
            e.window->setRenderTarget(QQuickRenderTarget{});
        }
        if (e.renderControlInitialized && e.renderControl) {
            e.renderControl->invalidate();
            e.renderControlInitialized = false;
        }
        if (e.window) {
            e.window->setGraphicsDevice(QQuickGraphicsDevice{});
            e.window->setVulkanInstance(nullptr);
        }
        if (m_compositor && e.sceneNode.isValid()) {
            m_compositor->scene().setExternalTextureId(e.sceneNode, 0);
            m_compositor->scene().setEnabled(e.sceneNode, false);
            e.backdrops.hide(m_compositor->scene());
        }
        if (m_renderer && e.externalTextureId != 0) {
            m_renderer->unregisterExternalTexture(e.externalTextureId);
            e.externalTextureId = 0;
        }
        e.renderTarget.reset();
        e.renderPassDesc.reset();
        e.depthStencil.reset();
        e.colorTexture.reset();
        e.pixelSize = {};
        e.renderTargetDpr = 1.0;
        e.hasPresentedFrame = false;
        e.dirty = true;
    }
    if (m_thumbnailStore) {
        m_thumbnailStore->clear();
    }
    QCoreApplication::sendPostedEvents(this, QEvent::MetaCall);
    releasePictures();
}

void InProcessOverlayManager::onAfterDeviceReset(bool recovered)
{
    if (m_shuttingDown || !recovered || !m_gpuDevice || !m_gpuDevice->isValid() || !m_gpuDevice->rhi() || !m_renderer
        || !m_renderer->isInitialized()) {
        return;
    }
    for (auto& entryPtr : m_entries) {
        if (!entryPtr) {
            continue;
        }
        OverlayEntry& e = *entryPtr;
        if (e.window) {
            QQuickGraphicsConfiguration gfxCfg = e.window->graphicsConfiguration();
            gfxCfg.setAutomaticPipelineCache(false);
            e.window->setGraphicsConfiguration(gfxCfg);
            e.window->setGraphicsDevice(QQuickGraphicsDevice::fromRhi(m_gpuDevice->rhi()));
            e.window->setVulkanInstance(m_gpuDevice->vulkanInstance());
        }
        e.externalTextureId = m_renderer->registerExternalTexture(nullptr, false);
        e.dirty = true;
        e.hasPresentedFrame = false;
        if (e.attached && e.window && e.window->isVisible() && m_compositor && !e.globalGeometry.isEmpty()) {
            m_compositor->damageGlobalRect(e.globalGeometry);
        }
    }
}

bool InProcessOverlayManager::cbPointerMotion(void* userData, std::uint32_t timeMs, double globalX, double globalY)
{
    auto* self = static_cast<InProcessOverlayManager*>(userData);
    return self && self->handlePointerMotion(timeMs, globalX, globalY);
}

void InProcessOverlayManager::cbPointerLeave(void* userData)
{
    if (auto* self = static_cast<InProcessOverlayManager*>(userData)) {
        self->handlePointerLeave();
    }
}

bool InProcessOverlayManager::cbPointerButton(void* userData, std::uint32_t timeMs, std::uint32_t button, bool pressed,
                                              double globalX, double globalY)
{
    auto* self = static_cast<InProcessOverlayManager*>(userData);
    return self && self->handlePointerButton(timeMs, button, pressed, globalX, globalY);
}

bool InProcessOverlayManager::cbPointerAxis(void* userData, std::uint32_t timeMs, std::uint32_t axis, double value,
                                            double globalX, double globalY)
{
    auto* self = static_cast<InProcessOverlayManager*>(userData);
    return self && self->handlePointerAxis(timeMs, axis, value, globalX, globalY);
}

bool InProcessOverlayManager::cbHasExclusiveKeyboard(void* userData)
{
    auto* self = static_cast<InProcessOverlayManager*>(userData);
    return self && self->hasExclusiveKeyboardOverlay();
}

bool InProcessOverlayManager::cbKey(void* userData, std::uint32_t timeMs, std::uint32_t evdevKeycode,
                                    std::uint32_t keysym, std::uint32_t mods, std::string_view utf8Text, bool pressed)
{
    auto* self = static_cast<InProcessOverlayManager*>(userData);
    return self && self->handleKey(timeMs, evdevKeycode, keysym, mods, utf8Text, pressed);
}

// ── Entry Lookup Helpers ─────────────────────────────────────────────────────

InProcessOverlayManager::OverlayEntry* InProcessOverlayManager::findEntry(const QQuickWindow* win) noexcept
{
    if (!win) {
        return nullptr;
    }
    for (auto& e : m_entries) {
        if (e && e->window.data() == win) {
            return e.get();
        }
    }
    return nullptr;
}

const InProcessOverlayManager::OverlayEntry* InProcessOverlayManager::findEntry(const QQuickWindow* win) const noexcept
{
    if (!win) {
        return nullptr;
    }
    for (const auto& e : m_entries) {
        if (e && e->window.data() == win) {
            return e.get();
        }
    }
    return nullptr;
}

InProcessOverlayManager::OverlayEntry* InProcessOverlayManager::findEntryById(std::uint64_t entryId) noexcept
{
    if (entryId == 0) {
        return nullptr;
    }
    for (auto& e : m_entries) {
        if (e && e->id == entryId) {
            return e.get();
        }
    }
    return nullptr;
}

InProcessOverlayManager::OverlayEntry*
InProcessOverlayManager::findEntryByHandle(const InProcessTransportHandle* handle) noexcept
{
    if (!handle) {
        return nullptr;
    }
    for (auto& e : m_entries) {
        if (e && e->activeHandle == handle) {
            return e.get();
        }
    }
    return nullptr;
}

const InProcessOverlayManager::OverlayEntry*
InProcessOverlayManager::findEntryByHandle(const InProcessTransportHandle* handle) const noexcept
{
    if (!handle) {
        return nullptr;
    }
    for (const auto& e : m_entries) {
        if (e && e->activeHandle == handle) {
            return e.get();
        }
    }
    return nullptr;
}

NodeId InProcessOverlayManager::sceneNodeForWindow(const QQuickWindow* win) const noexcept
{
    const OverlayEntry* e = findEntry(win);
    return e ? e->sceneNode : NodeId{};
}

RectI InProcessOverlayManager::globalGeometryForWindow(const QQuickWindow* win) const noexcept
{
    const OverlayEntry* e = findEntry(win);
    return e ? e->globalGeometry : RectI{};
}

std::vector<NodeId> InProcessOverlayManager::backdropNodesForWindow(const QQuickWindow* win) const
{
    const OverlayEntry* e = findEntry(win);
    return e ? e->backdrops.nodes() : std::vector<NodeId>{};
}

// ── Window Creation & Layer Attachment ───────────────────────────────────────

QQuickWindow* InProcessOverlayManager::createOverlayWindow(const PhosphorLayer::WindowCreateArgs& args)
{
    if (m_shuttingDown || !m_compositor) {
        return nullptr;
    }

    auto* rc = new QQuickRenderControl();
    auto* win = new QQuickWindow(rc);
    rc->setParent(win);
    win->setProperty("_q_renderControl", true);

    if (args.screen) {
        win->setScreen(args.screen);
    }

    if (m_gpuDevice && m_gpuDevice->isValid() && m_gpuDevice->rhi()) {
        QQuickGraphicsConfiguration gfxCfg = win->graphicsConfiguration();
        gfxCfg.setAutomaticPipelineCache(false);
        win->setGraphicsConfiguration(gfxCfg);
        win->setGraphicsDevice(QQuickGraphicsDevice::fromRhi(m_gpuDevice->rhi()));
        if (m_gpuDevice->vulkanInstance()) {
            win->setVulkanInstance(m_gpuDevice->vulkanInstance());
        }
    }

    auto entry = std::make_unique<OverlayEntry>();
    const std::uint64_t entryId = m_nextEntryId++;
    entry->id = entryId;
    entry->window = win;
    entry->renderControl = rc;
    entry->layer = args.layer;
    entry->scope = args.scope;
    if (args.screen) {
        entry->screenName = args.screen->name();
    }

    const NodeId layerParent = m_compositor->layerRoot(toCompositorLayer(args.layer));
    const std::string debugName =
        args.scope.isEmpty() ? std::string("overlay") : ("overlay:" + args.scope.toUtf8().toStdString());
    entry->sceneNode = m_compositor->scene().createNode(NodeKind::Overlay, layerParent, debugName);
    m_compositor->scene().setEnabled(entry->sceneNode, false);

    if (m_renderer && m_renderer->isInitialized()) {
        entry->externalTextureId = m_renderer->registerExternalTexture(nullptr, false);
    }

    OverlayEntry* rawEntry = entry.get();
    m_entries.push_back(std::move(entry));

    auto markDirty = [this, wPtr = QPointer<QQuickWindow>(win)]() {
        if (m_shuttingDown || !wPtr) {
            return;
        }
        OverlayEntry* e = findEntry(wPtr.data());
        if (!e) {
            return;
        }
        e->dirty = true;
        if (e->attached && e->window && e->window->isVisible() && m_compositor && !e->globalGeometry.isEmpty()) {
            m_compositor->damageGlobalRect(e->globalGeometry);
        }
    };
    QObject::connect(rc, &QQuickRenderControl::renderRequested, this, markDirty);
    QObject::connect(rc, &QQuickRenderControl::sceneChanged, this, markDirty);

    QObject::connect(win, &QWindow::visibleChanged, this, [this, entryId](bool visible) {
        onWindowVisibilityChanged(entryId, visible);
    });
    QObject::connect(win, &QWindow::widthChanged, this, [this, wPtr = QPointer<QQuickWindow>(win)](int) {
        if (OverlayEntry* e = findEntry(wPtr.data()); e && e->attached && !e->inGeometrySync) {
            recomputeEntryGeometry(*e);
        }
    });
    QObject::connect(win, &QWindow::heightChanged, this, [this, wPtr = QPointer<QQuickWindow>(win)](int) {
        if (OverlayEntry* e = findEntry(wPtr.data()); e && e->attached && !e->inGeometrySync) {
            recomputeEntryGeometry(*e);
        }
    });
    QObject::connect(win, &QObject::destroyed, this, [this, entryId]() {
        onWindowDestroyed(entryId);
    });

    rawEntry->outputId = resolveOutputForEntry(*rawEntry);
    return win;
}

std::unique_ptr<PhosphorLayer::ITransportHandle>
InProcessOverlayManager::attachOverlayWindow(QQuickWindow* win, const PhosphorLayer::TransportAttachArgs& args)
{
    if (m_shuttingDown || !win) {
        return nullptr;
    }
    OverlayEntry* entry = findEntry(win);
    if (!entry) {
        qCWarning(lcPhosphorOverlays) << "attachOverlayWindow called for unknown QQuickWindow";
        return nullptr;
    }

    auto handle = std::make_unique<InProcessTransportHandle>(this, win);
    entry->activeHandle = handle.get();
    entry->attached = true;
    entry->attachOrder = m_nextAttachOrder++;
    entry->layer = args.layer;
    entry->anchors = args.anchors;
    entry->margins = args.margins;
    entry->exclusiveZone = args.exclusiveZone;
    entry->keyboard = args.keyboard;
    entry->scope = args.scope;
    if (args.screen) {
        entry->screenName = args.screen->name();
        entry->outputId = {};
        win->setScreen(args.screen);
    }
    entry->outputId = resolveOutputForEntry(*entry);

    if (m_compositor && entry->sceneNode.isValid()) {
        m_compositor->scene().reparent(entry->sceneNode, m_compositor->layerRoot(toCompositorLayer(entry->layer)));
        entry->backdrops.restack(m_compositor->scene(), entry->sceneNode);
    }

    recomputeEntryGeometry(*entry);
    entry->configured = true;
    entry->dirty = true;
    syncExclusiveKeyboardTarget();
    return handle;
}

void InProcessOverlayManager::detachOverlayHandle(InProcessTransportHandle* handle)
{
    OverlayEntry* entry = findEntryByHandle(handle);
    if (!entry) {
        return;
    }
    entry->activeHandle = nullptr;
    entry->attached = false;
    entry->configured = false;
    entry->keyboard = PhosphorLayer::KeyboardInteractivity::None;
    entry->hasPresentedFrame = false;

    if (m_compositor && entry->sceneNode.isValid()) {
        m_compositor->scene().setEnabled(entry->sceneNode, false);
        entry->backdrops.hide(m_compositor->scene());
        if (!entry->globalGeometry.isEmpty()) {
            m_compositor->damageGlobalRect(entry->globalGeometry);
        }
    }

    if (m_hoveredEntryId == entry->id) {
        sendLeaveToHoveredOverlay();
    }
    if (m_grabbedEntryId == entry->id) {
        m_grabbedWindow.clear();
        m_grabbedEntryId = 0;
        m_pressedButtons = Qt::NoButton;
    }

    syncExclusiveKeyboardTarget();
}

void InProcessOverlayManager::setHandleMargins(InProcessTransportHandle* handle, QMargins margins)
{
    if (OverlayEntry* entry = findEntryByHandle(handle); entry && entry->margins != margins) {
        entry->margins = margins;
        recomputeEntryGeometry(*entry);
    }
}

void InProcessOverlayManager::setHandleLayer(InProcessTransportHandle* handle, PhosphorLayer::Layer layer)
{
    if (OverlayEntry* entry = findEntryByHandle(handle); entry && entry->layer != layer) {
        entry->layer = layer;
        if (m_compositor && entry->sceneNode.isValid()) {
            m_compositor->scene().reparent(entry->sceneNode, m_compositor->layerRoot(toCompositorLayer(layer)));
            entry->backdrops.restack(m_compositor->scene(), entry->sceneNode);
            if (!entry->globalGeometry.isEmpty()) {
                m_compositor->damageGlobalRect(entry->globalGeometry);
            }
        }
        syncExclusiveKeyboardTarget();
    }
}

void InProcessOverlayManager::setHandleExclusiveZone(InProcessTransportHandle* handle, int zone)
{
    if (OverlayEntry* entry = findEntryByHandle(handle); entry && entry->exclusiveZone != zone) {
        entry->exclusiveZone = zone;
        recomputeEntryGeometry(*entry);
    }
}

void InProcessOverlayManager::setHandleKeyboardInteractivity(InProcessTransportHandle* handle,
                                                             PhosphorLayer::KeyboardInteractivity keyboard)
{
    if (OverlayEntry* entry = findEntryByHandle(handle); entry && entry->keyboard != keyboard) {
        entry->keyboard = keyboard;
        syncExclusiveKeyboardTarget();
    }
}

void InProcessOverlayManager::setHandleAnchors(InProcessTransportHandle* handle, PhosphorLayer::Anchors anchors)
{
    if (OverlayEntry* entry = findEntryByHandle(handle); entry && entry->anchors != anchors) {
        entry->anchors = anchors;
        recomputeEntryGeometry(*entry);
    }
}

void InProcessOverlayManager::setHandleDesiredSize(InProcessTransportHandle* handle, QSize size)
{
    if (OverlayEntry* entry = findEntryByHandle(handle); entry && entry->desiredSize != size) {
        entry->desiredSize = size;
        recomputeEntryGeometry(*entry);
    }
}

bool InProcessOverlayManager::isHandleConfigured(const InProcessTransportHandle* handle) const noexcept
{
    const OverlayEntry* entry = findEntryByHandle(handle);
    return entry && entry->configured;
}

QSize InProcessOverlayManager::handleConfiguredSize(const InProcessTransportHandle* handle) const noexcept
{
    const OverlayEntry* entry = findEntryByHandle(handle);
    if (!entry || !entry->configured) {
        return {};
    }
    return QSize(entry->globalGeometry.width, entry->globalGeometry.height);
}

// ── Output & Geometry Sync ───────────────────────────────────────────────────

OutputId InProcessOverlayManager::resolveOutputForEntry(const OverlayEntry& entry) const noexcept
{
    if (!m_compositor) {
        return {};
    }
    if (!entry.screenName.isEmpty()) {
        const QByteArray utf8 = entry.screenName.toUtf8();
        const OutputId byName =
            m_compositor->outputByName(std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())));
        if (const OutputHot* oh = m_compositor->outputs().hot(byName); oh && oh->enabled) {
            return byName;
        }
    }
    if (entry.outputId.isValid()) {
        if (const OutputHot* oh = m_compositor->outputs().hot(entry.outputId); oh && oh->enabled) {
            return entry.outputId;
        }
    }
    if (entry.window && entry.window->screen()) {
        const QByteArray utf8 = entry.window->screen()->name().toUtf8();
        const OutputId byScreen =
            m_compositor->outputByName(std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())));
        if (const OutputHot* oh = m_compositor->outputs().hot(byScreen); oh && oh->enabled) {
            return byScreen;
        }
    }
    for (const OutputId oid : m_compositor->outputs().ids()) {
        if (const OutputHot* oh = m_compositor->outputs().hot(oid); oh && oh->enabled) {
            return oid;
        }
    }
    return {};
}

void InProcessOverlayManager::recomputeEntryGeometry(OverlayEntry& entry)
{
    if (!m_compositor || !entry.window) {
        return;
    }
    entry.outputId = resolveOutputForEntry(entry);
    const OutputHot* const oh = m_compositor->outputs().hot(entry.outputId);
    if (!oh || !oh->enabled || oh->logicalGeometry.isEmpty()) {
        return;
    }

    const RectI oldGeom = entry.globalGeometry;
    const RectI bounds = entry.exclusiveZone == -1 ? oh->logicalGeometry : oh->workArea();
    entry.dpr = (oh->fractionalScale > 0.0) ? oh->fractionalScale : 1.0;

    const bool left = entry.anchors.testFlag(PhosphorLayer::Anchor::Left);
    const bool right = entry.anchors.testFlag(PhosphorLayer::Anchor::Right);
    const bool top = entry.anchors.testFlag(PhosphorLayer::Anchor::Top);
    const bool bottom = entry.anchors.testFlag(PhosphorLayer::Anchor::Bottom);

    const int fallbackW = entry.desiredSize.width() > 0
        ? entry.desiredSize.width()
        : (entry.window->width() > 0 ? entry.window->width() : bounds.width);
    const int fallbackH = entry.desiredSize.height() > 0
        ? entry.desiredSize.height()
        : (entry.window->height() > 0 ? entry.window->height() : bounds.height);

    std::int32_t x = bounds.x;
    std::int32_t w = std::max(1, fallbackW);
    if (left && right) {
        x = bounds.x + entry.margins.left();
        w = std::max<std::int32_t>(1, bounds.width - entry.margins.left() - entry.margins.right());
    } else if (left) {
        x = bounds.x + entry.margins.left();
    } else if (right) {
        x = static_cast<std::int32_t>(bounds.right64()) - entry.margins.right() - w;
    } else {
        x = bounds.x + (bounds.width - w) / 2;
    }

    std::int32_t y = bounds.y;
    std::int32_t h = std::max(1, fallbackH);
    if (top && bottom) {
        y = bounds.y + entry.margins.top();
        h = std::max<std::int32_t>(1, bounds.height - entry.margins.top() - entry.margins.bottom());
    } else if (top) {
        y = bounds.y + entry.margins.top();
    } else if (bottom) {
        y = static_cast<std::int32_t>(bounds.bottom64()) - entry.margins.bottom() - h;
    } else {
        y = bounds.y + (bounds.height - h) / 2;
    }

    entry.globalGeometry = RectI{x, y, w, h};

    const QRect targetRect(x, y, w, h);
    if (entry.window->geometry() != targetRect) {
        entry.inGeometrySync = true;
        entry.window->setGeometry(targetRect);
        entry.inGeometrySync = false;
    }

    if (entry.sceneNode.isValid()) {
        m_compositor->scene().setGeometry(entry.sceneNode, entry.globalGeometry);
    }

    if (oldGeom != entry.globalGeometry) {
        entry.dirty = true;
        if (entry.attached && entry.window->isVisible()) {
            if (!oldGeom.isEmpty()) {
                m_compositor->damageGlobalRect(oldGeom);
            }
            if (!entry.globalGeometry.isEmpty()) {
                m_compositor->damageGlobalRect(entry.globalGeometry);
            }
        }
    }
}

void InProcessOverlayManager::onOutputChanged(OutputId outputId)
{
    for (auto& e : m_entries) {
        if (!e || !e->attached) {
            continue;
        }
        if (e->outputId == outputId || !e->outputId.isValid()) {
            recomputeEntryGeometry(*e);
        }
    }
}

void InProcessOverlayManager::onOutputRemoved(OutputId outputId)
{
    for (auto& e : m_entries) {
        if (!e || e->outputId != outputId) {
            continue;
        }
        e->outputId = {};
        if (e->attached) {
            recomputeEntryGeometry(*e);
        }
    }
}

// ── GPU Render Targets & Pre-Frame Rendering ─────────────────────────────────

void InProcessOverlayManager::releaseEntryGpuResources(OverlayEntry& entry)
{
    if (m_renderer && entry.externalTextureId != 0) {
        m_renderer->updateExternalTexture(entry.externalTextureId, nullptr, false);
    }
    // Release renderTarget before renderPassDesc, depthStencil, and colorTexture.
    if (m_gpuDevice && m_gpuDevice->isValid()) {
        const std::uint64_t serial = m_renderer ? m_renderer->frameSerial() : 0;
        m_gpuDevice->deferredDestroy().enqueue(std::move(entry.renderTarget), serial);
        m_gpuDevice->deferredDestroy().enqueue(std::move(entry.renderPassDesc), serial);
        m_gpuDevice->deferredDestroy().enqueue(std::move(entry.depthStencil), serial);
        m_gpuDevice->deferredDestroy().enqueue(std::move(entry.colorTexture), serial);
    } else {
        entry.renderTarget.reset();
        entry.renderPassDesc.reset();
        entry.depthStencil.reset();
        entry.colorTexture.reset();
    }
    entry.pixelSize = {};
    entry.renderTargetDpr = 1.0;
}

void InProcessOverlayManager::releasePictures()
{
    const std::lock_guard<std::mutex> lock(m_retireCtx->mutex);
    for (QRhiTexture* const picture : m_retireCtx->pictures) {
        picture->destroy();
    }
}

void InProcessOverlayManager::retireThumbnailTexture(std::unique_ptr<QRhiTexture> texture)
{
    if (!texture) {
        return;
    }
    if (m_gpuDevice && m_gpuDevice->isValid() && !m_shuttingDown) {
        const std::uint64_t serial = m_renderer ? m_renderer->frameSerial() : 0;
        m_gpuDevice->deferredDestroy().enqueue(std::move(texture), serial);
    } else {
        texture.reset();
    }
}

bool InProcessOverlayManager::ensureEntryRenderTarget(OverlayEntry& entry, const QSize& desiredPixelSize)
{
    if (!m_gpuDevice || !m_gpuDevice->isValid() || !m_gpuDevice->rhi() || !entry.window) {
        return false;
    }
    if (entry.renderTarget && entry.colorTexture && entry.pixelSize == desiredPixelSize) {
        if (std::abs(entry.renderTargetDpr - entry.dpr) > 1e-4) {
            QQuickRenderTarget qRt = QQuickRenderTarget::fromRhiRenderTarget(entry.renderTarget.get());
            qRt.setDevicePixelRatio(entry.dpr);
            entry.window->setRenderTarget(qRt);
            entry.renderTargetDpr = entry.dpr;
            entry.dirty = true;
        }
        return true;
    }

    QRhi* rhi = m_gpuDevice->rhi();
    entry.window->setRenderTarget(QQuickRenderTarget{});
    releaseEntryGpuResources(entry);

    auto colorTex = std::unique_ptr<QRhiTexture>(rhi->newTexture(
        QRhiTexture::RGBA8, desiredPixelSize, 1, QRhiTexture::RenderTarget | QRhiTexture::UsedAsTransferSource));
    if (!colorTex || !colorTex->create()) {
        qCWarning(lcPhosphorOverlays) << "Failed to create overlay color texture" << desiredPixelSize;
        return false;
    }

    auto ds =
        std::unique_ptr<QRhiRenderBuffer>(rhi->newRenderBuffer(QRhiRenderBuffer::DepthStencil, desiredPixelSize, 1));
    if (!ds || !ds->create()) {
        qCWarning(lcPhosphorOverlays) << "Failed to create overlay depth-stencil buffer" << desiredPixelSize;
        return false;
    }

    QRhiTextureRenderTargetDescription rtDesc;
    rtDesc.setColorAttachments({QRhiColorAttachment(colorTex.get())});
    rtDesc.setDepthStencilBuffer(ds.get());
    std::unique_ptr<QRhiRenderPassDescriptor> rpDesc;
    auto rt = std::unique_ptr<QRhiTextureRenderTarget>(rhi->newTextureRenderTarget(rtDesc));
    if (!rt) {
        return false;
    }
    rpDesc.reset(rt->newCompatibleRenderPassDescriptor());
    if (!rpDesc) {
        rt.reset();
        return false;
    }
    rt->setRenderPassDescriptor(rpDesc.get());
    if (!rt->create()) {
        rt.reset();
        qCWarning(lcPhosphorOverlays) << "Failed to create overlay QRhiTextureRenderTarget";
        return false;
    }

    entry.colorTexture = std::move(colorTex);
    entry.depthStencil = std::move(ds);
    entry.renderPassDesc = std::move(rpDesc);
    entry.renderTarget = std::move(rt);
    entry.pixelSize = desiredPixelSize;
    entry.renderTargetDpr = entry.dpr;

    QQuickRenderTarget qRt = QQuickRenderTarget::fromRhiRenderTarget(entry.renderTarget.get());
    qRt.setDevicePixelRatio(entry.dpr);
    entry.window->setRenderTarget(qRt);
    if (m_renderer && entry.externalTextureId != 0) {
        m_renderer->updateExternalTexture(entry.externalTextureId, entry.colorTexture.get(), rhi->isYUpInFramebuffer());
    }
    entry.dirty = true;
    return true;
}

void InProcessOverlayManager::syncBackdropBlur()
{
    const BlurParams blur =
        m_compositor->isBackgroundBlurAvailable() ? blurParams(m_compositor->effectsConfig()) : BlurParams{};
    if (m_backdropBlur == blur) {
        return;
    }
    m_backdropBlur = blur;
    for (const auto& entry : m_entries) {
        if (entry) {
            entry->dirty = true;
        }
    }
}

void InProcessOverlayManager::renderPendingOverlays(std::uint32_t timestampMs)
{
    if (m_shuttingDown || m_inPreFrame || !m_compositor) {
        return;
    }
    m_inPreFrame = true;
    auto resetFlag = [this]() {
        m_inPreFrame = false;
    };

    syncOverlayFonts();
    if (m_animDriver && m_animDriverInstalled) {
        m_animDriver->advanceTo(timestampMs);
    }
    Q_EMIT frameStarting();

    if (m_shuttingDown || !m_compositor || m_compositor->isSessionLocked()) {
        resetFlag();
        return;
    }

    syncBackdropBlur();

    // Snapshot window pointers so QML callbacks during polishItems() cannot
    // invalidate iteration if they add or destroy overlay windows.
    std::vector<QPointer<QQuickWindow>> snapshot;
    snapshot.reserve(m_entries.size());
    for (const auto& e : m_entries) {
        if (e && e->window) {
            snapshot.push_back(e->window);
        }
    }

    for (const QPointer<QQuickWindow>& winPtr : snapshot) {
        if (m_shuttingDown || !winPtr) {
            continue;
        }
        OverlayEntry* entry = findEntry(winPtr.data());
        if (!entry || !entry->attached || !entry->renderControl) {
            continue;
        }
        if (!winPtr->isVisible()) {
            continue;
        }

        if (entry->globalGeometry.isEmpty()) {
            recomputeEntryGeometry(*entry);
            if (entry->globalGeometry.isEmpty()) {
                continue;
            }
        }

        const int pw = std::clamp<int>(
            static_cast<int>(std::lround(static_cast<double>(entry->globalGeometry.width) * entry->dpr)), 1,
            kMaxOverlayDimensionPx);
        const int ph = std::clamp<int>(
            static_cast<int>(std::lround(static_cast<double>(entry->globalGeometry.height) * entry->dpr)), 1,
            kMaxOverlayDimensionPx);

        if (m_gpuDevice && m_gpuDevice->isValid() && m_gpuDevice->rhi()) {
            if (!ensureEntryRenderTarget(*entry, QSize(pw, ph))) {
                continue;
            }
            if (!entry->renderControlInitialized) {
                if (!entry->renderControl->initialize()) {
                    qCWarning(lcPhosphorOverlays) << "QQuickRenderControl::initialize() failed for" << entry->scope;
                    continue;
                }
                entry->renderControlInitialized = true;
                entry->dirty = true;
            }

            if (!entry->dirty && entry->hasPresentedFrame) {
                continue;
            }

            // Clear dirty before polishItems() so continuous animations requesting
            // another frame during polish/sync/render remain latched for next tick.
            entry->dirty = false;
            QPointer<QQuickRenderControl> rcPtr = entry->renderControl;
            // QML runs in each step, and can hide the window or delete it.
            const auto stillShows = [&] {
                entry = !m_shuttingDown && winPtr && rcPtr ? findEntry(winPtr.data()) : nullptr;
                return entry && entry->attached && entry->renderControlInitialized && winPtr->isVisible();
            };
            if (entry->reportedDpr != entry->renderTargetDpr) {
                entry->reportedDpr = entry->renderTargetDpr;
                // Qt Quick compares the scale of the render target at this event, and not when the target changes.
                QEvent scaleChange(QEvent::DevicePixelRatioChange);
                QCoreApplication::sendEvent(winPtr.data(), &scaleChange);
                if (!stillShows()) {
                    continue;
                }
            }
            rcPtr->polishItems();
            if (!stillShows()) {
                continue;
            }
            OverlayBackdrops::mark(*winPtr, m_backdropBlur.isActive());
            if (!stillShows()) {
                continue;
            }
            entry->backdrops.update(m_compositor->scene(), *winPtr, entry->sceneNode, entry->globalGeometry,
                                    m_backdropBlur);

            rcPtr->beginFrame();
            rcPtr->sync();
            rcPtr->render();
            rcPtr->endFrame();

            if (m_shuttingDown || !winPtr) {
                continue;
            }
            entry = findEntry(winPtr.data());
            if (!entry || !entry->attached || !winPtr->isVisible()) {
                continue;
            }

            entry->hasPresentedFrame = true;
            ++m_presentedOverlayFrames;

            if (entry->sceneNode.isValid() && entry->externalTextureId != 0) {
                m_compositor->scene().setExternalTextureId(entry->sceneNode, entry->externalTextureId);
                m_compositor->scene().setGeometry(entry->sceneNode, entry->globalGeometry);
                m_compositor->scene().setEnabled(entry->sceneNode, true);
                m_compositor->damageGlobalRect(entry->globalGeometry);
            }

            QMetaObject::invokeMethod(winPtr.data(), &QQuickWindow::frameSwapped, Qt::QueuedConnection);
        } else if (entry->dirty || !entry->hasPresentedFrame) {
            // Non-GPU fallback (for example headless logic tests without GpuDevice):
            // fulfill the frameSwapped contract cleanly without rendering pixels.
            entry->dirty = false;
            entry->hasPresentedFrame = true;
            ++m_presentedOverlayFrames;
            QMetaObject::invokeMethod(winPtr.data(), &QQuickWindow::frameSwapped, Qt::QueuedConnection);
        }
    }

    resetFlag();
}

void InProcessOverlayManager::onWindowVisibilityChanged(std::uint64_t entryId, bool visible)
{
    OverlayEntry* entry = findEntryById(entryId);
    if (!entry) {
        return;
    }
    entry->visible = visible;
    if (visible) {
        if (entry->attached) {
            recomputeEntryGeometry(*entry);
            entry->dirty = true;
            entry->hasPresentedFrame = false;
            if (m_compositor && !entry->globalGeometry.isEmpty()) {
                m_compositor->damageGlobalRect(entry->globalGeometry);
            }
        }
    } else {
        entry->hasPresentedFrame = false;
        if (m_compositor && entry->sceneNode.isValid()) {
            m_compositor->scene().setEnabled(entry->sceneNode, false);
            entry->backdrops.hide(m_compositor->scene());
            if (!entry->globalGeometry.isEmpty()) {
                m_compositor->damageGlobalRect(entry->globalGeometry);
            }
        }
        if (m_hoveredEntryId == entry->id) {
            sendLeaveToHoveredOverlay();
        }
        if (m_grabbedEntryId == entry->id) {
            m_grabbedWindow.clear();
            m_grabbedEntryId = 0;
            m_pressedButtons = Qt::NoButton;
        }
    }
    syncExclusiveKeyboardTarget();
}

void InProcessOverlayManager::onWindowDestroyed(std::uint64_t entryId)
{
    if (m_shuttingDown) {
        return;
    }
    auto it = std::find_if(m_entries.begin(), m_entries.end(), [entryId](const std::unique_ptr<OverlayEntry>& e) {
        return e && e->id == entryId;
    });
    if (it == m_entries.end()) {
        return;
    }

    OverlayEntry& e = **it;
    e.activeHandle = nullptr;
    e.renderControlInitialized = false;
    releaseEntryGpuResources(e);
    if (m_renderer && e.externalTextureId != 0) {
        m_renderer->unregisterExternalTexture(e.externalTextureId);
        e.externalTextureId = 0;
    }
    if (m_compositor && e.sceneNode.isValid()) {
        if (!e.globalGeometry.isEmpty()) {
            m_compositor->damageGlobalRect(e.globalGeometry);
        }
        e.backdrops.destroy(m_compositor->scene());
        m_compositor->scene().destroyNode(e.sceneNode);
        e.sceneNode = {};
    }

    if (m_hoveredEntryId == entryId) {
        m_hoveredWindow.clear();
        m_hoveredEntryId = 0;
    }
    if (m_grabbedEntryId == entryId) {
        m_grabbedWindow.clear();
        m_grabbedEntryId = 0;
        m_pressedButtons = Qt::NoButton;
    }

    m_entries.erase(it);
    syncExclusiveKeyboardTarget();
}

// ── Exclusive Keyboard & Input Routing ───────────────────────────────────────

InProcessOverlayManager::OverlayEntry* InProcessOverlayManager::exclusiveKeyboardEntry() noexcept
{
    OverlayEntry* best = nullptr;
    for (auto& ePtr : m_entries) {
        OverlayEntry* e = ePtr.get();
        if (!e || !e->attached || !e->visible) {
            continue;
        }
        if (e->keyboard != PhosphorLayer::KeyboardInteractivity::Exclusive) {
            continue;
        }
        if (!best || layerRank(e->layer) > layerRank(best->layer)
            || (layerRank(e->layer) == layerRank(best->layer) && e->attachOrder > best->attachOrder)) {
            best = e;
        }
    }
    return best;
}

const InProcessOverlayManager::OverlayEntry* InProcessOverlayManager::exclusiveKeyboardEntry() const noexcept
{
    const OverlayEntry* best = nullptr;
    for (const auto& ePtr : m_entries) {
        const OverlayEntry* e = ePtr.get();
        if (!e || !e->attached || !e->visible) {
            continue;
        }
        if (e->keyboard != PhosphorLayer::KeyboardInteractivity::Exclusive) {
            continue;
        }
        if (!best || layerRank(e->layer) > layerRank(best->layer)
            || (layerRank(e->layer) == layerRank(best->layer) && e->attachOrder > best->attachOrder)) {
            best = e;
        }
    }
    return best;
}

bool InProcessOverlayManager::hasExclusiveKeyboardOverlay() const noexcept
{
    return exclusiveKeyboardEntry() != nullptr;
}

QQuickWindow* InProcessOverlayManager::exclusiveKeyboardWindow() const noexcept
{
    const OverlayEntry* e = exclusiveKeyboardEntry();
    return e ? e->window.data() : nullptr;
}

void InProcessOverlayManager::syncExclusiveKeyboardTarget()
{
    if (m_shuttingDown) {
        return;
    }
    OverlayEntry* target = exclusiveKeyboardEntry();
    const std::uint64_t nextId = target ? target->id : 0;
    if (nextId == m_exclusiveEntryId) {
        return;
    }
    m_exclusiveEntryId = nextId;
    if (target && target->window) {
        // The window tells that it is visible before its platform window is, and a request in between has no effect.
        // Without an active window, the first key would go to no item.
        QMetaObject::invokeMethod(target->window.data(), &QWindow::requestActivate, Qt::QueuedConnection);
    }
    if (m_compositor) {
        m_compositor->refreshKeyboardFocus();
    }
}

InProcessOverlayManager::OverlayEntry* InProcessOverlayManager::hitTestInteractiveOverlay(double globalX,
                                                                                          double globalY) noexcept
{
    OverlayEntry* best = nullptr;
    for (auto& ePtr : m_entries) {
        OverlayEntry* e = ePtr.get();
        if (!e || !e->attached || !e->visible || !e->window) {
            continue;
        }
        if (e->window->flags().testFlag(Qt::WindowTransparentForInput)) {
            continue;
        }
        const RectI& g = e->globalGeometry;
        if (g.isEmpty()) {
            continue;
        }
        if (globalX < static_cast<double>(g.x) || globalX >= static_cast<double>(g.right64())
            || globalY < static_cast<double>(g.y) || globalY >= static_cast<double>(g.bottom64())) {
            continue;
        }
        if (!best || layerRank(e->layer) > layerRank(best->layer)
            || (layerRank(e->layer) == layerRank(best->layer) && e->attachOrder > best->attachOrder)) {
            best = e;
        }
    }
    return best;
}

void InProcessOverlayManager::sendLeaveToHoveredOverlay()
{
    const QPointer<QWindow> prev = m_hoveredWindow;
    m_hoveredWindow.clear();
    m_hoveredEntryId = 0;
    if (prev) {
        QEvent leaveEv(QEvent::Leave);
        QCoreApplication::sendEvent(prev.data(), &leaveEv);
    }
}

Qt::KeyboardModifiers InProcessOverlayManager::currentQtModifiers() const noexcept
{
    return m_compositor ? modMaskToQt(m_compositor->input().keymap().activeModifiers()) : Qt::NoModifier;
}

bool InProcessOverlayManager::handlePointerMotion(std::uint32_t /*timeMs*/, double globalX, double globalY)
{
    OverlayEntry* target = nullptr;
    if (m_grabbedEntryId != 0) {
        OverlayEntry* grabbed = findEntryById(m_grabbedEntryId);
        if (grabbed && grabbed->attached && grabbed->window && grabbed->window->isVisible()
            && !grabbed->window->flags().testFlag(Qt::WindowTransparentForInput)) {
            target = grabbed;
        } else {
            m_grabbedWindow.clear();
            m_grabbedEntryId = 0;
            m_pressedButtons = Qt::NoButton;
        }
    }
    if (!target) {
        target = hitTestInteractiveOverlay(globalX, globalY);
    }
    if (!target || !target->window) {
        sendLeaveToHoveredOverlay();
        return false;
    }

    const std::uint64_t targetId = target->id;
    QPointer<QQuickWindow> win = target->window;
    const QPointF localPos(globalX - static_cast<double>(target->globalGeometry.x),
                           globalY - static_cast<double>(target->globalGeometry.y));
    const QPointF globalPos(globalX, globalY);

    if (m_hoveredEntryId != targetId) {
        sendLeaveToHoveredOverlay();
        if (!win) {
            return true;
        }
        m_hoveredWindow = win;
        m_hoveredEntryId = targetId;
        QEnterEvent enterEv(localPos, localPos, globalPos);
        QCoreApplication::sendEvent(win.data(), &enterEv);
    }
    if (!win) {
        return true;
    }

    QMouseEvent moveEv(QEvent::MouseMove, localPos, localPos, globalPos, Qt::NoButton, m_pressedButtons,
                       currentQtModifiers());
    QCoreApplication::sendEvent(win.data(), &moveEv);
    return true;
}

void InProcessOverlayManager::handlePointerLeave()
{
    sendLeaveToHoveredOverlay();
    m_grabbedWindow.clear();
    m_grabbedEntryId = 0;
    m_pressedButtons = Qt::NoButton;
}

bool InProcessOverlayManager::handlePointerButton(std::uint32_t /*timeMs*/, std::uint32_t button, bool pressed,
                                                  double globalX, double globalY)
{
    const Qt::MouseButton qtButton = evdevButtonToQt(button);
    OverlayEntry* target = nullptr;
    bool releasedGrab = false;

    if (pressed) {
        if (m_grabbedEntryId != 0) {
            OverlayEntry* grabbed = findEntryById(m_grabbedEntryId);
            if (grabbed && grabbed->attached && grabbed->window && grabbed->window->isVisible()
                && !grabbed->window->flags().testFlag(Qt::WindowTransparentForInput)) {
                target = grabbed;
            } else {
                m_grabbedWindow.clear();
                m_grabbedEntryId = 0;
                m_pressedButtons = Qt::NoButton;
            }
        }
        if (!target) {
            target = hitTestInteractiveOverlay(globalX, globalY);
        }
        if (!target || !target->window) {
            return false;
        }
        if (qtButton == Qt::NoButton) {
            return true;
        }
        m_pressedButtons |= qtButton;
        m_grabbedWindow = target->window;
        m_grabbedEntryId = target->id;
    } else {
        if (m_grabbedEntryId == 0) {
            return false;
        }
        target = findEntryById(m_grabbedEntryId);
        if (qtButton != Qt::NoButton) {
            m_pressedButtons &= ~qtButton;
        }
        if (m_pressedButtons == Qt::NoButton) {
            m_grabbedWindow.clear();
            m_grabbedEntryId = 0;
            releasedGrab = true;
        }
        if (!target || !target->window || !target->attached || !target->window->isVisible()) {
            return true;
        }
        if (qtButton == Qt::NoButton) {
            return true;
        }
    }

    const std::uint64_t targetId = target->id;
    QPointer<QQuickWindow> win = target->window;
    const QPointF localPos(globalX - static_cast<double>(target->globalGeometry.x),
                           globalY - static_cast<double>(target->globalGeometry.y));
    const QPointF globalPos(globalX, globalY);

    if (m_hoveredEntryId != targetId) {
        sendLeaveToHoveredOverlay();
        if (!win) {
            return true;
        }
        m_hoveredWindow = win;
        m_hoveredEntryId = targetId;
        QEnterEvent enterEv(localPos, localPos, globalPos);
        QCoreApplication::sendEvent(win.data(), &enterEv);
    }
    if (!win) {
        return true;
    }

    QMouseEvent mouseEv(pressed ? QEvent::MouseButtonPress : QEvent::MouseButtonRelease, localPos, localPos, globalPos,
                        qtButton, m_pressedButtons, currentQtModifiers());
    QCoreApplication::sendEvent(win.data(), &mouseEv);

    if (releasedGrab) {
        OverlayEntry* underPointer = hitTestInteractiveOverlay(globalX, globalY);
        if (!underPointer || underPointer->id != targetId) {
            sendLeaveToHoveredOverlay();
        }
    }
    return true;
}

bool InProcessOverlayManager::handlePointerAxis(std::uint32_t /*timeMs*/, std::uint32_t axis, double value,
                                                double globalX, double globalY)
{
    OverlayEntry* target = m_grabbedEntryId != 0 ? findEntryById(m_grabbedEntryId) : nullptr;
    if (!target || !target->attached || !target->window || !target->window->isVisible()
        || target->window->flags().testFlag(Qt::WindowTransparentForInput)) {
        target = hitTestInteractiveOverlay(globalX, globalY);
    }
    if (!target || !target->window) {
        return false;
    }

    QPointer<QQuickWindow> win = target->window;
    const QPointF localPos(globalX - static_cast<double>(target->globalGeometry.x),
                           globalY - static_cast<double>(target->globalGeometry.y));
    const QPointF globalPos(globalX, globalY);

    // Wayland positive vertical axis scrolls downward, which maps to negative Qt angleDelta.y().
    // Standard 15-degree step is 120 eighths of a degree per 10 logical axis units.
    // Leave pixelDelta null so Qt Quick Flickable/ScrollView applies standard angleDelta wheel steps.
    const int deltaEighths = static_cast<int>(std::lround(-value * 12.0));
    const QPoint angleDelta = (axis == 0) ? QPoint(0, deltaEighths) : QPoint(deltaEighths, 0);

    QWheelEvent wheelEv(localPos, globalPos, QPoint(), angleDelta, m_pressedButtons, currentQtModifiers(),
                        Qt::NoScrollPhase, false);
    QCoreApplication::sendEvent(win.data(), &wheelEv);
    return true;
}

bool InProcessOverlayManager::handleKey(std::uint32_t /*timeMs*/, std::uint32_t evdevKeycode, std::uint32_t keysym,
                                        std::uint32_t mods, std::string_view utf8Text, bool pressed)
{
    OverlayEntry* target = exclusiveKeyboardEntry();
    if (!target || !target->window) {
        return false;
    }
    QQuickWindow* win = target->window.data();
    if (!win->isActive()) {
        win->requestActivate();
    }

    const int qtKey = xkbKeysymToQtKey(keysym);
    const Qt::KeyboardModifiers qtMods = modMaskToQt(mods);
    const QString text = utf8Text.empty() ? QString{} : utf8ToQString(utf8Text);

    QKeyEvent keyEv(pressed ? QEvent::KeyPress : QEvent::KeyRelease, qtKey, qtMods, evdevKeycode + 8u, keysym, mods,
                    text);
    QCoreApplication::sendEvent(win, &keyEv);
    return true;
}

// ── ISurfacePresentationHost Implementation ──────────────────────────────────

PhosphorEngineRuntime::ISurfacePresentationHost::RenderBackend
InProcessOverlayManager::presentationRenderBackend() const
{
    PhosphorEngineRuntime::ISurfacePresentationHost::RenderBackend rb;
    if (m_gpuDevice && m_gpuDevice->isValid()) {
        rb.vulkanInstance = m_gpuDevice->vulkanInstance();
    }
    rb.shareGraphicsDevice = false;
    return rb;
}

void InProcessOverlayManager::configureOverlayQmlEngine(QQmlEngine& engine)
{
    // The theme of the overlays follows the shell. While no shell publishes an
    // appearance, it uses the dark scheme of the design system.
    if (auto* const theme = engine.singletonInstance<QObject*>("Phosphor.Design", "Theme")) {
        theme->setProperty("scheme", QStringLiteral("dark"));
        new OverlayPalette(theme);
    }
    if (auto* const metrics = engine.singletonInstance<QObject*>("Phosphor.Design", "Metrics")) {
        m_fontMetrics.push_back(metrics);
        syncOverlayFonts();
    }
    if (!m_thumbnailStore) {
        return;
    }
    engine.addImageProvider(QString::fromLatin1(kThumbnailProviderId),
                            new InProcessThumbnailProvider(m_thumbnailStore));
}

static QString viewPictureHandle(ViewId view)
{
    return QStringLiteral("view-") + QString::number(view.raw);
}

void InProcessOverlayManager::syncOverlayFonts()
{
    if (!m_compositor) {
        return;
    }
    const AppearanceConfig& appearance = m_compositor->appearanceConfig();
    const float textScale = m_compositor->decorationStyle().textScale;
    if (m_interfaceFontSource != m_compositor->interfaceFont() || m_fixedWidthFontSource != appearance.fixedWidthFont
        || m_textScaleSource != textScale) {
        m_interfaceFontSource = m_compositor->interfaceFont();
        m_fixedWidthFontSource = appearance.fixedWidthFont;
        m_textScaleSource = textScale;
        m_fontsSyncedTo = 0;
    }
    if (m_fontsSyncedTo == m_fontMetrics.size()) {
        return;
    }
    const QString uiFont = QString::fromStdString(m_interfaceFontSource);
    const QString monoFont = QString::fromStdString(m_fixedWidthFontSource);
    std::erase_if(m_fontMetrics, [](const QPointer<QObject>& metrics) {
        return metrics.isNull();
    });
    // The shell publishes a percentage. A float of it can be a little less, and half a pixel would then round down.
    const double textScaleOfTheUser = std::round(m_textScaleSource * 100.0) / 100.0;
    for (const QPointer<QObject>& metrics : m_fontMetrics) {
        metrics->setProperty("uiFont", uiFont);
        metrics->setProperty("monoFont", monoFont);
        metrics->setProperty("textScale", textScaleOfTheUser);
    }
    m_fontsSyncedTo = m_fontMetrics.size();
}

bool InProcessOverlayManager::importThumbnailTexture(
    const QString& compositorHandle, QRhiTexture* texture,
    const PhosphorEngineRuntime::ISurfacePresentationHost::RevealThumbnail& reveal, QRect source)
{
    if (compositorHandle.isEmpty() || !texture || !m_gpuDevice || !m_gpuDevice->isValid() || !m_gpuDevice->rhi()
        || !m_thumbnailStore) {
        return false;
    }
    QRhi* rhi = m_gpuDevice->rhi();
    if (rhi->isRecordingFrame()) {
        return false;
    }
    if (!texture->flags().testFlag(QRhiTexture::UsedAsTransferSource)) {
        return false;
    }

    const QRect whole(QPoint(), texture->pixelSize());
    source = source.isNull() ? whole : source.intersected(whole);
    if (source.isEmpty()) {
        return false;
    }

    // A picture is much smaller on the screen than the window, so it needs its smaller levels.
    constexpr QRhiTexture::Flags kLevels = QRhiTexture::MipMapped | QRhiTexture::UsedWithGenerateMips;
    const bool levels = rhi->isTextureFormatSupported(texture->format(), kLevels);
    auto copyRaw = std::unique_ptr<QRhiTexture>(
        rhi->newTexture(texture->format(), source.size(), 1, levels ? kLevels : QRhiTexture::Flags{}));
    if (!copyRaw || !copyRaw->create()) {
        return false;
    }

    QRhiCommandBuffer* cb = nullptr;
    if (rhi->beginOffscreenFrame(&cb) != QRhi::FrameOpSuccess || !cb) {
        return false;
    }
    QRhiResourceUpdateBatch* batch = rhi->nextResourceUpdateBatch();
    QRhiTextureCopyDescription part;
    part.setPixelSize(source.size());
    part.setSourceTopLeft(source.topLeft());
    batch->copyTexture(copyRaw.get(), texture, part);
    if (levels) {
        batch->generateMips(copyRaw.get());
    }
    cb->resourceUpdate(batch);
    if (rhi->endOffscreenFrame() != QRhi::FrameOpSuccess) {
        return false;
    }

    auto ctx = m_retireCtx;
    auto deleter = [ctx](QRhiTexture* rawTex) {
        if (!rawTex) {
            return;
        }
        std::unique_lock<std::mutex> lock(ctx->mutex);
        if (!ctx->manager) {
            std::erase(ctx->pictures, rawTex);
            lock.unlock();
            delete rawTex;
            return;
        }
        if (QThread::currentThread() != ctx->mainThread) {
            InProcessOverlayManager* target = ctx->manager;
            // Keep ctx->mutex locked across invokeMethod so shutdown() cannot
            // destroy target while Qt queues the meta-call event. The picture stays in the list until the call runs,
            // so that a device that ends before it frees the picture too.
            QMetaObject::invokeMethod(
                target,
                [ctx, rawTex]() {
                    std::unique_lock<std::mutex> innerLock(ctx->mutex);
                    std::erase(ctx->pictures, rawTex);
                    if (ctx->manager) {
                        InProcessOverlayManager* mgr = ctx->manager;
                        innerLock.unlock();
                        mgr->retireThumbnailTexture(std::unique_ptr<QRhiTexture>(rawTex));
                    } else {
                        innerLock.unlock();
                        delete rawTex;
                    }
                },
                Qt::QueuedConnection);
        } else {
            InProcessOverlayManager* mgr = ctx->manager;
            std::erase(ctx->pictures, rawTex);
            lock.unlock();
            mgr->retireThumbnailTexture(std::unique_ptr<QRhiTexture>(rawTex));
        }
    };
    {
        const std::lock_guard<std::mutex> lock(ctx->mutex);
        ctx->pictures.push_back(copyRaw.get());
    }
    std::shared_ptr<QRhiTexture> sharedTex(copyRaw.release(), std::move(deleter));
    const std::uint64_t rev = m_thumbnailStore->nextRevision();
    const QString encoded = QString::fromUtf8(QUrl::toPercentEncoding(compositorHandle));
    const QString url = QStringLiteral("image://") + QString::fromLatin1(kThumbnailProviderId) + QLatin1Char('/')
        + encoded + QStringLiteral("?rev=") + QString::number(rev);
    m_thumbnailStore->store(compositorHandle, std::move(sharedTex), url);
    if (reveal) {
        reveal(url);
    }
    return true;
}

QString InProcessOverlayManager::captureViewPicture(ViewId view)
{
    const ViewHot* const vh = m_compositor ? m_compositor->views().hot(view) : nullptr;
    if (!vh || !isGpuMode()) {
        return {};
    }
    // The scene has no decoration for a minimized window, but its surface keeps the last content.
    SnapshotCaptureResult shot;
    const RectI frame = vh->minimized ? vh->geometry : m_compositor->viewFrameGeometry(view);
    const auto texture = m_renderer->captureViewPicture(*m_compositor, view, !vh->minimized, shot);
    if (!texture || shot.canvasRect.isEmpty()) {
        return {};
    }
    const double scale = static_cast<double>(texture->pixelSize().width()) / shot.canvasRect.width;
    const QRect source(QPointF((frame.x - shot.canvasRect.x) * scale, (frame.y - shot.canvasRect.y) * scale).toPoint(),
                       QSizeF(frame.width * scale, frame.height * scale).toSize());
    const QString handle = viewPictureHandle(view);
    return importThumbnailTexture(handle, texture.get(), {}, source) ? thumbnailUrlFor(handle) : QString();
}

void InProcessOverlayManager::dropViewPicture(ViewId view)
{
    if (m_thumbnailStore) {
        m_thumbnailStore->remove(viewPictureHandle(view));
    }
}

QString InProcessOverlayManager::thumbnailUrlFor(const QString& compositorHandle) const
{
    return m_thumbnailStore ? m_thumbnailStore->urlFor(compositorHandle) : QString{};
}

void InProcessOverlayManager::clearThumbnails()
{
    if (m_thumbnailStore) {
        m_thumbnailStore->clear();
    }
}

} // namespace Phosphor
