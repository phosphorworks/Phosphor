// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/FramePlan.h>

#include <PhosphorIpc/IpcCallContext.h>

#include <QObject>
#include <QString>
#include <QVariantMap>

#include <cstdint>
#include <functional>

namespace Phosphor {

class Compositor;
class GpuDevice;
class Renderer;

/**
 * @brief Test-only IPC target registered under "test" exclusively when
 *        phosphor is started with --test-mode (workspace#6 Phase 2).
 *
 * Exposes:
 *   - test.capture(outputName, pngPath): read back output framebuffer and save PNG
 *   - test.dump(): structured snapshot of outputs, views, surfaces, stats, debug mode
 *   - test.setDebugMode(mode): switch debug render mode flags at runtime
 *   - test.renderNow(): force one synchronous compositor + GPU render frame
 */
class TestIpcTarget final : public QObject, protected PhosphorIpc::IpcCallContext
{
    Q_OBJECT

public:
    TestIpcTarget(Compositor* compositor, GpuDevice* device, Renderer* renderer,
                  std::function<std::uint32_t()> clockMsFn, QObject* parent = nullptr);
    ~TestIpcTarget() override = default;

    Q_INVOKABLE QVariantMap capture(const QString& outputName = {}, const QString& pngPath = {});
    Q_INVOKABLE QVariantMap dump();
    Q_INVOKABLE QVariantMap setDebugMode(const QString& mode);
    Q_INVOKABLE QVariantMap renderNow();

    /// Parse comma-separated debug mode tokens ("none", "damage=rerender",
    /// "damage=highlight", "highlight-transparent").
    [[nodiscard]] static bool parseDebugModeString(const QString& text, DebugRenderMode& outMode);
    [[nodiscard]] static QString formatDebugModeString(DebugRenderMode mode);

private:
    Compositor* m_compositor = nullptr;
    GpuDevice* m_device = nullptr;
    Renderer* m_renderer = nullptr;
    std::function<std::uint32_t()> m_clockMsFn;
};

} // namespace Phosphor
