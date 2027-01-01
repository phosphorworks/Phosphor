// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <backend/IBackend.h>
#include <core/Handle.h>
#include <qpa/AccessibilityBridge.h>

#include <QtGui/private/qbasicvulkanplatforminstance_p.h>
#include <QtGui/qpa/qplatformbackingstore.h>
#include <QtGui/qpa/qplatformintegration.h>
#include <QtGui/qpa/qplatformintegrationplugin.h>
#include <QtGui/qpa/qplatformnativeinterface.h>
#include <QtGui/qpa/qplatformscreen.h>
#include <QtGui/qpa/qplatformservices.h>
#include <QtGui/qpa/qplatformwindow.h>

#include <chrono>
#include <memory>
#include <unordered_map>

namespace Phosphor {

/**
 * @brief Platform Vulkan instance for the static `phosphor` QPA plugin
 *        (workspace#32 section 9).
 *
 * Loads libvulkan directly and never claims swapchain presentation support,
 * because Phosphor renders into offscreen / GBM / headless images and presents
 * through its own backends.
 */
class PhosphorVulkanInstance final : public QBasicPlatformVulkanInstance
{
public:
    explicit PhosphorVulkanInstance(QVulkanInstance* instance);
    ~PhosphorVulkanInstance() override = default;

    void createOrAdoptInstance() override;
    bool supportsPresent(VkPhysicalDevice physicalDevice, uint32_t queueFamilyIndex, QWindow* window) override;

private:
    QVulkanInstance* m_instance = nullptr;
};

/**
 * @brief QPlatformScreen mirroring a Phosphor compositor output (geometry,
 *        scale, refresh rate, connector name, and EDID identifiers).
 */
class PhosphorScreen final : public QPlatformScreen
{
public:
    PhosphorScreen(OutputId id, const OutputHot& hot, const OutputCold& cold);
    ~PhosphorScreen() override = default;

    void updateFromOutput(const OutputHot& hot, const OutputCold& cold);

    [[nodiscard]] OutputId outputId() const noexcept
    {
        return m_outputId;
    }

    QRect geometry() const override
    {
        return m_pixelGeometry;
    }
    int depth() const override
    {
        return 32;
    }
    QImage::Format format() const override
    {
        return QImage::Format_ARGB32_Premultiplied;
    }
    qreal devicePixelRatio() const override
    {
        return m_devicePixelRatio;
    }
    qreal refreshRate() const override
    {
        return m_refreshRate;
    }
    QString name() const override
    {
        return m_name;
    }
    QString manufacturer() const override
    {
        return m_manufacturer;
    }
    QString model() const override
    {
        return m_model;
    }
    QString serialNumber() const override
    {
        return m_serialNumber;
    }

private:
    OutputId m_outputId;
    QRect m_pixelGeometry;
    qreal m_devicePixelRatio = 1.0;
    qreal m_refreshRate = 60.0;
    QString m_name;
    QString m_manufacturer;
    QString m_model;
    QString m_serialNumber;
};

/**
 * @brief Offscreen-style QPlatformWindow for the `phosphor` QPA plugin.
 *
 * Emits handleGeometryChange on setGeometry() so overlay resizes propagate
 * cleanly, and logs a warning if exposed without a QQuickRenderControl.
 */
class PhosphorWindow final : public QPlatformWindow
{
public:
    explicit PhosphorWindow(QWindow* window);
    ~PhosphorWindow() override = default;

    void setGeometry(const QRect& rect) override;
    void setVisible(bool visible) override;
    /// The scale of the output. The default of Qt is 1, whatever the screen has.
    qreal devicePixelRatio() const override
    {
        return screen()->devicePixelRatio();
    }
    WId winId() const override
    {
        return m_winId;
    }

private:
    WId m_winId = 0;
};

class PhosphorBackingStore final : public QPlatformBackingStore
{
public:
    explicit PhosphorBackingStore(QWindow* window);
    ~PhosphorBackingStore() override = default;

    QPaintDevice* paintDevice() override;
    void flush(QWindow* window, const QRegion& region, const QPoint& offset) override;
    void resize(const QSize& size, const QRegion& staticContents) override;

private:
    QImage m_image;
};

/**
 * @brief Static QPA platform integration for Phosphor (workspace#32 section 9).
 *
 * Supplies QVulkanInstance, fontconfig fonts, Unix event dispatcher, and
 * QScreens synchronized dynamically with Phosphor's compositor outputs.
 */
class PhosphorPlatformIntegration final : public QPlatformIntegration
{
public:
    PhosphorPlatformIntegration();
    ~PhosphorPlatformIntegration() override;

    static PhosphorPlatformIntegration* instance() noexcept;

    void initialize() override;
    bool hasCapability(Capability cap) const override;
    QPlatformWindow* createPlatformWindow(QWindow* window) const override;
    QPlatformBackingStore* createPlatformBackingStore(QWindow* window) const override;
    QAbstractEventDispatcher* createEventDispatcher() const override;
    QPlatformFontDatabase* fontDatabase() const override;
    QPlatformNativeInterface* nativeInterface() const override;
    QPlatformServices* services() const override;
    QPlatformVulkanInstance* createPlatformVulkanInstance(QVulkanInstance* instance) const override;
    QStringList themeNames() const override;
    QPlatformTheme* createPlatformTheme(const QString& name) const override;
    QPlatformAccessibility* accessibility() const override;

    /// Let a screen reader on @p sessionBus read the QML surfaces. Without this call, Phosphor opens no bus for it.
    void startAccessibility(const QDBusConnection& sessionBus,
                            std::chrono::milliseconds retryDelay = AccessibilityBridge::kRetryDelay);
    /// End the connection to the screen reader while the application still exists.
    void stopAccessibility();

    /// Synchronize Qt's QScreen list with compositor outputs.
    void syncOutputAdded(OutputId id, const OutputHot& hot, const OutputCold& cold);
    void syncOutputUpdated(OutputId id, const OutputHot& hot, const OutputCold& cold);
    void syncOutputRemoved(OutputId id);

private:
    void removePlaceholderIfPresent();
    void ensurePlaceholderIfEmpty();

    std::unique_ptr<QPlatformFontDatabase> m_fontDatabase;
    std::unique_ptr<QPlatformNativeInterface> m_nativeInterface;
    std::unique_ptr<QPlatformServices> m_services;
    std::unique_ptr<AccessibilityBridge> m_accessibility;
    std::unordered_map<OutputId, PhosphorScreen*> m_screens;
    PhosphorScreen* m_placeholderScreen = nullptr;
};

class PhosphorIntegrationPlugin final : public QPlatformIntegrationPlugin
{
    Q_OBJECT
    Q_PLUGIN_METADATA(IID QPlatformIntegrationFactoryInterface_iid FILE "phosphor_qpa.json")

public:
    QPlatformIntegration* create(const QString& system, const QStringList& paramList) override;
};

} // namespace Phosphor
