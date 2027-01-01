// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <qpa/PhosphorPlatformIntegration.h>

#include <QtCore/QDir>
#include <QtCore/QLoggingCategory>
#include <QtCore/QPointer>
#include <QtCore/QStandardPaths>
#include <QtGui/QGuiApplication>
#include <QtGui/QWindow>
#include <QtGui/private/qgenericunixeventdispatcher_p.h>
#include <QtGui/private/qgenericunixfontdatabase_p.h>
#include <QtGui/qpa/qplatformtheme.h>
#include <QtGui/qpa/qwindowsysteminterface.h>

#include <atomic>
#include <cmath>

namespace Phosphor {

namespace {

Q_LOGGING_CATEGORY(lcPhosphorQpa, "phosphor.qpa")

PhosphorPlatformIntegration* g_integrationInstance = nullptr;
std::atomic<WId> g_nextWinId{1};

/// Tells Qt where the icon themes are. Without it, Qt looks for them only in its
/// resources, and no icon of an application has a picture.
class PhosphorPlatformTheme final : public QPlatformTheme
{
public:
    QVariant themeHint(ThemeHint hint) const override
    {
        switch (hint) {
        case IconThemeSearchPaths: {
            QStringList paths = dataDirectories(QStringLiteral("icons"));
            const QDir legacy(QDir::homePath() + QStringLiteral("/.icons"));
            if (legacy.exists()) {
                paths.prepend(legacy.path());
            }
            return paths;
        }
        case IconFallbackSearchPaths:
            return dataDirectories(QStringLiteral("pixmaps"));
        // Qt looks in hicolor by itself only when the icon theme is installed.
        case SystemIconFallbackThemeName:
            return QStringLiteral("hicolor");
        default:
            return QPlatformTheme::themeHint(hint);
        }
    }

private:
    static QStringList dataDirectories(const QString& name)
    {
        return QStandardPaths::locateAll(QStandardPaths::GenericDataLocation, name, QStandardPaths::LocateDirectory);
    }
};

OutputHot makePlaceholderHot()
{
    OutputHot hot;
    hot.logicalGeometry = RectI{0, 0, 1280, 720};
    hot.pixelWidth = 1280;
    hot.pixelHeight = 720;
    hot.refreshMilliHz = 60000;
    hot.wlScale = 1;
    hot.fractionalScale = 1.0;
    hot.enabled = true;
    return hot;
}

OutputCold makePlaceholderCold()
{
    OutputCold cold;
    cold.name = "PHOSPHOR-PLACEHOLDER";
    cold.make = "Phosphor";
    cold.model = "Placeholder";
    cold.serial = "0";
    return cold;
}

} // namespace

// ── PhosphorVulkanInstance ──────────────────────────────────────────────────

PhosphorVulkanInstance::PhosphorVulkanInstance(QVulkanInstance* instance)
    : m_instance(instance)
{
    loadVulkanLibrary(QStringLiteral("vulkan"), 1);
}

void PhosphorVulkanInstance::createOrAdoptInstance()
{
    initInstance(m_instance, {});
}

bool PhosphorVulkanInstance::supportsPresent(VkPhysicalDevice /*physicalDevice*/, uint32_t /*queueFamilyIndex*/,
                                             QWindow* /*window*/)
{
    return false;
}

// ── PhosphorScreen ──────────────────────────────────────────────────────────

PhosphorScreen::PhosphorScreen(OutputId id, const OutputHot& hot, const OutputCold& cold)
    : m_outputId(id)
{
    updateFromOutput(hot, cold);
}

void PhosphorScreen::updateFromOutput(const OutputHot& hot, const OutputCold& cold)
{
    m_devicePixelRatio = hot.fractionalScale > 0.0 ? hot.fractionalScale : 1.0;
    // Qt 6 QPlatformScreen::geometry() uses logical coordinates when devicePixelRatio()
    // is overridden directly without scaling logicalDpi().
    m_pixelGeometry = QRect(hot.logicalGeometry.x, hot.logicalGeometry.y, std::max(1, hot.logicalGeometry.width),
                            std::max(1, hot.logicalGeometry.height));
    m_refreshRate = hot.refreshMilliHz > 0 ? static_cast<qreal>(hot.refreshMilliHz) / 1000.0 : 60.0;
    m_name = QString::fromStdString(cold.name);
    m_manufacturer = QString::fromStdString(cold.make);
    m_model = QString::fromStdString(cold.model);
    m_serialNumber = QString::fromStdString(cold.serial);
}

// ── PhosphorWindow ──────────────────────────────────────────────────────────

PhosphorWindow::PhosphorWindow(QWindow* window)
    : QPlatformWindow(window)
    , m_winId(g_nextWinId.fetch_add(1, std::memory_order_relaxed))
{
    if (window) {
        QPlatformWindow::setGeometry(window->geometry());
    }
}

void PhosphorWindow::setGeometry(const QRect& rect)
{
    QPlatformWindow::setGeometry(rect);
    if (window()) {
        QWindowSystemInterface::handleGeometryChange(window(), rect);
    }
}

void PhosphorWindow::setVisible(bool visible)
{
    QPlatformWindow::setVisible(visible);
    if (!window()) {
        return;
    }
    if (visible) {
        if (window()->surfaceType() == QSurface::VulkanSurface && !window()->property("_q_renderControl").isValid()) {
            qCWarning(lcPhosphorQpa)
                << "Exposing Vulkan window without a render control on the phosphor QPA plugin; no swapchain exists";
        }
        const QRect exposeRect(QPoint(0, 0), geometry().size());
        QWindowSystemInterface::handleExposeEvent(window(), QRegion(exposeRect));
    } else {
        QWindowSystemInterface::handleExposeEvent(window(), QRegion());
    }
}

// ── PhosphorBackingStore ────────────────────────────────────────────────────

PhosphorBackingStore::PhosphorBackingStore(QWindow* window)
    : QPlatformBackingStore(window)
{
}

QPaintDevice* PhosphorBackingStore::paintDevice()
{
    return &m_image;
}

void PhosphorBackingStore::flush(QWindow* /*window*/, const QRegion& /*region*/, const QPoint& /*offset*/)
{
}

void PhosphorBackingStore::resize(const QSize& size, const QRegion& /*staticContents*/)
{
    const QSize valid(std::max(1, size.width()), std::max(1, size.height()));
    if (m_image.size() != valid) {
        m_image = QImage(valid, QImage::Format_ARGB32_Premultiplied);
        m_image.fill(Qt::transparent);
    }
}

// ── PhosphorPlatformIntegration ─────────────────────────────────────────────

PhosphorPlatformIntegration::PhosphorPlatformIntegration()
    : m_fontDatabase(std::make_unique<QGenericUnixFontDatabase>())
    , m_nativeInterface(std::make_unique<QPlatformNativeInterface>())
    , m_services(std::make_unique<QPlatformServices>())
{
    g_integrationInstance = this;
}

PhosphorPlatformIntegration::~PhosphorPlatformIntegration()
{
    if (g_integrationInstance == this) {
        g_integrationInstance = nullptr;
    }
    m_screens.clear();
    m_placeholderScreen = nullptr;
}

PhosphorPlatformIntegration* PhosphorPlatformIntegration::instance() noexcept
{
    return g_integrationInstance;
}

void PhosphorPlatformIntegration::initialize()
{
    ensurePlaceholderIfEmpty();
}

bool PhosphorPlatformIntegration::hasCapability(Capability cap) const
{
    switch (cap) {
    case ThreadedPixmaps:
    case NonFullScreenWindows:
    case WindowManagement:
    case RhiBasedRendering:
        return true;
    case OpenGL:
    case ThreadedOpenGL:
    case BufferQueueingOpenGL:
    case OpenGLOnRasterSurface:
        return false;
    default:
        return QPlatformIntegration::hasCapability(cap);
    }
}

QPlatformWindow* PhosphorPlatformIntegration::createPlatformWindow(QWindow* window) const
{
    return new PhosphorWindow(window);
}

QPlatformBackingStore* PhosphorPlatformIntegration::createPlatformBackingStore(QWindow* window) const
{
    return new PhosphorBackingStore(window);
}

QAbstractEventDispatcher* PhosphorPlatformIntegration::createEventDispatcher() const
{
    return createUnixEventDispatcher();
}

QPlatformFontDatabase* PhosphorPlatformIntegration::fontDatabase() const
{
    return m_fontDatabase.get();
}

QPlatformNativeInterface* PhosphorPlatformIntegration::nativeInterface() const
{
    return m_nativeInterface.get();
}

QPlatformServices* PhosphorPlatformIntegration::services() const
{
    return m_services.get();
}

QPlatformVulkanInstance* PhosphorPlatformIntegration::createPlatformVulkanInstance(QVulkanInstance* instance) const
{
    return new PhosphorVulkanInstance(instance);
}

QStringList PhosphorPlatformIntegration::themeNames() const
{
    return {QStringLiteral("phosphor")};
}

QPlatformTheme* PhosphorPlatformIntegration::createPlatformTheme(const QString& /*name*/) const
{
    // Qt asks for the name in QT_QPA_PLATFORMTHEME first and takes the first
    // theme that it gets. No plugin has that name when Qt asks here.
    return new PhosphorPlatformTheme;
}

QPlatformAccessibility* PhosphorPlatformIntegration::accessibility() const
{
    if (m_accessibility && m_accessibility->platformAccessibility()) {
        return m_accessibility->platformAccessibility();
    }
    return QPlatformIntegration::accessibility();
}

void PhosphorPlatformIntegration::startAccessibility(const QDBusConnection& sessionBus,
                                                     std::chrono::milliseconds retryDelay)
{
    m_accessibility = std::make_unique<AccessibilityBridge>(sessionBus, retryDelay);
}

void PhosphorPlatformIntegration::stopAccessibility()
{
    m_accessibility.reset();
}

void PhosphorPlatformIntegration::removePlaceholderIfPresent()
{
    if (m_placeholderScreen) {
        PhosphorScreen* const old = m_placeholderScreen;
        m_placeholderScreen = nullptr;
        QWindowSystemInterface::handleScreenRemoved(old);
    }
}

void PhosphorPlatformIntegration::ensurePlaceholderIfEmpty()
{
    if (m_screens.empty() && !m_placeholderScreen) {
        auto* screen = new PhosphorScreen(OutputId{}, makePlaceholderHot(), makePlaceholderCold());
        m_placeholderScreen = screen;
        QWindowSystemInterface::handleScreenAdded(screen, /*isPrimary=*/true);
    }
}

void PhosphorPlatformIntegration::syncOutputAdded(OutputId id, const OutputHot& hot, const OutputCold& cold)
{
    if (!id.isValid()) {
        return;
    }
    if (const auto it = m_screens.find(id); it != m_screens.end()) {
        syncOutputUpdated(id, hot, cold);
        return;
    }
    const bool isPrimary = m_screens.empty();
    auto* screen = new PhosphorScreen(id, hot, cold);
    m_screens.emplace(id, screen);
    QWindowSystemInterface::handleScreenAdded(screen, isPrimary);
    removePlaceholderIfPresent();
}

void PhosphorPlatformIntegration::syncOutputUpdated(OutputId id, const OutputHot& hot, const OutputCold& cold)
{
    const auto it = m_screens.find(id);
    if (it == m_screens.end() || !it->second) {
        return;
    }
    PhosphorScreen* const screen = it->second;
    screen->updateFromOutput(hot, cold);
    if (screen->screen()) {
        QWindowSystemInterface::handleScreenGeometryChange(screen->screen(), screen->geometry(),
                                                           screen->availableGeometry());
        QWindowSystemInterface::handleScreenRefreshRateChange(screen->screen(), screen->refreshRate());
        // A window keeps its own copy of the scale. Qt updates it only when the platform tells it to. The next frame
        // can start before the event loop runs again, so this does not wait. A window can delete another one here.
        QList<QPointer<QWindow>> windows;
        for (QWindow* const window : QGuiApplication::topLevelWindows()) {
            if (window->handle() && window->screen() == screen->screen()) {
                windows.append(window);
            }
        }
        for (const QPointer<QWindow>& window : std::as_const(windows)) {
            if (window && window->handle()) {
                QWindowSystemInterface::handleWindowDevicePixelRatioChanged<
                    QWindowSystemInterface::SynchronousDelivery>(window);
            }
        }
    }
}

void PhosphorPlatformIntegration::syncOutputRemoved(OutputId id)
{
    const auto it = m_screens.find(id);
    if (it == m_screens.end()) {
        return;
    }
    PhosphorScreen* const screen = it->second;
    m_screens.erase(it);
    if (m_screens.empty()) {
        ensurePlaceholderIfEmpty();
    }
    if (screen) {
        QWindowSystemInterface::handleScreenRemoved(screen);
    }
}

// ── PhosphorIntegrationPlugin ───────────────────────────────────────────────

QPlatformIntegration* PhosphorIntegrationPlugin::create(const QString& system, const QStringList& /*paramList*/)
{
    if (system.compare(QStringLiteral("phosphor"), Qt::CaseInsensitive) == 0) {
        return new PhosphorPlatformIntegration();
    }
    return nullptr;
}

} // namespace Phosphor
