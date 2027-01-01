// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <ipc/IpcTargetContext.h>

#include <core/FramePlan.h>
#include <core/Handle.h>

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
 *   - test.capture(output, pngPath): read back output framebuffer and save PNG
 *   - test.dump(): structured snapshot of outputs, views, surfaces, stats, debug mode
 *   - test.setDebugMode(mode): switch debug render mode flags at runtime
 *   - test.renderNow(): force one synchronous compositor + GPU render frame
 *   - test.recordStart(output, path): stream every frame of an output to a file or FIFO as raw RGBA8888 at
 *     the output's refresh rate, for video capture (see OutputRecorder)
 *   - test.recordStop(output): end the stream and return its totals. An empty name stops the only recording
 *   - test.setTouchConnected(connected): connect or remove the virtual touch screen
 *   - test.touchDown(touchId, x, y, output, sendFrame): inject a virtual touch contact down event
 *   - test.touchMotion(touchId, x, y, output, sendFrame): inject a virtual touch contact motion event
 *   - test.touchUp(touchId, sendFrame): inject a virtual touch contact release event
 *   - test.touchFrame(): send wl_touch.frame to clients with pending touch events
 *   - test.touchCancel(): cancel all active touch points
 */
class TestIpcTarget final : public QObject, protected IpcTargetContext
{
    Q_OBJECT

public:
    TestIpcTarget(Compositor* compositor, GpuDevice* device, Renderer* renderer,
                  std::function<std::uint32_t()> clockMsFn, QObject* parent = nullptr);
    ~TestIpcTarget() override = default;

    Q_INVOKABLE QVariantMap capture(const QString& output = {}, const QString& pngPath = {});
    Q_INVOKABLE QVariantMap dump();
    Q_INVOKABLE QVariantMap setDebugMode(const QString& mode);
    Q_INVOKABLE QVariantMap renderNow();
    Q_INVOKABLE QVariantMap recordStart(const QString& output, const QString& path);
    Q_INVOKABLE QVariantMap recordStop(const QString& output = {});
    Q_INVOKABLE QVariantMap setTouchConnected(bool connected);
    Q_INVOKABLE QVariantMap touchDown(int touchId, double x, double y, const QString& output = {},
                                      bool sendFrame = true);
    Q_INVOKABLE QVariantMap touchMotion(int touchId, double x, double y, const QString& output = {},
                                        bool sendFrame = true);
    Q_INVOKABLE QVariantMap touchUp(int touchId, bool sendFrame = true);
    Q_INVOKABLE QVariantMap touchFrame();
    Q_INVOKABLE QVariantMap touchCancel();

    /// Parse comma-separated debug mode tokens ("none", "damage=rerender",
    /// "damage=highlight", "highlight-transparent").
    [[nodiscard]] static bool parseDebugModeString(const QString& text, DebugRenderMode& outMode);
    [[nodiscard]] static QString formatDebugModeString(DebugRenderMode mode);

private:
    /// The enabled output named @p output, or the first enabled output when the name is empty.
    [[nodiscard]] OutputId findOutput(const QString& output, QString* resolvedName) const;

    GpuDevice* m_device = nullptr;
    Renderer* m_renderer = nullptr;
    std::function<std::uint32_t()> m_clockMsFn;
};

} // namespace Phosphor
