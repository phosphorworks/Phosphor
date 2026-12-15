// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Compositor.h>

#include <PhosphorCompositor/HostTypes.h>
#include <PhosphorCompositor/IHost.h>

#include <QObject>
#include <QPointer>
#include <QTimer>
#include <QVector>

#include <cstdint>
#include <functional>
#include <memory>
#include <unordered_map>

namespace Phosphor {

/**
 * @brief Direct in-process PhosphorCompositor::IHost over Phosphor::Compositor.
 *
 * Converts Phosphor::ViewId <-> PhosphorCompositor::WindowId and
 * Phosphor::OutputId <-> PhosphorCompositor::OutputId in O(1) using the
 * identical (generation << 32) | index generational packing.
 */
class PhosphorHost final : public QObject, public PhosphorCompositor::IHost
{
    Q_OBJECT

public:
    explicit PhosphorHost(Compositor* compositor, QObject* parent = nullptr);
    ~PhosphorHost() override;

    PhosphorHost(const PhosphorHost&) = delete;
    PhosphorHost& operator=(const PhosphorHost&) = delete;

    [[nodiscard]] static constexpr PhosphorCompositor::WindowId toWindowId(ViewId id) noexcept
    {
        return id.isValid() ? PhosphorCompositor::WindowId{id.raw} : PhosphorCompositor::WindowId{};
    }

    [[nodiscard]] static constexpr ViewId toViewId(PhosphorCompositor::WindowId id) noexcept
    {
        return id.isValid() ? ViewId{id.value} : ViewId{};
    }

    [[nodiscard]] static constexpr PhosphorCompositor::OutputId toOutputId(OutputId id) noexcept
    {
        return id.isValid() ? PhosphorCompositor::OutputId{id.raw} : PhosphorCompositor::OutputId{};
    }

    [[nodiscard]] static constexpr OutputId toCompositorOutputId(PhosphorCompositor::OutputId id) noexcept
    {
        return id.isValid() ? OutputId{id.value} : OutputId{};
    }

    /// Convert xdg_toplevel_resize_edge bitmask to PhosphorCompositor::MoveResizeEdge.
    [[nodiscard]] static PhosphorCompositor::MoveResizeEdge toMoveResizeEdge(std::uint32_t xdgEdges) noexcept;

    /// Optional resolver returning the canonical composite window ID for a live ViewId.
    using CanonicalIdResolver = std::function<QString(ViewId)>;
    void setCanonicalIdResolver(CanonicalIdResolver resolver);

    // ── Compositor -> Host observer fan-out triggers ─────────────────────
    void notifyWindowAdded(ViewId id);
    void notifyWindowClosed(ViewId id);
    void notifyWindowChanged(ViewId id, PhosphorCompositor::WindowChangeFlags changes);
    void notifyWindowMoveResizeStarted(ViewId id, bool isResize, PhosphorCompositor::MoveResizeEdge edges);
    void notifyWindowMoveResizeEnded(ViewId id, bool isResize);
    void notifyOutputsChanged();
    void notifyOutputRemoved(OutputId id);
    void notifyCurrentDesktopChanged(WorkspaceId activeWorkspace);

    // ── PhosphorCompositor::IHost ────────────────────────────────────────
    void addObserver(PhosphorCompositor::IHostObserver* observer) override;
    void removeObserver(PhosphorCompositor::IHostObserver* observer) override;

    [[nodiscard]] bool isWindowAlive(PhosphorCompositor::WindowId id) const override;
    [[nodiscard]] bool isOutputAlive(PhosphorCompositor::OutputId id) const override;

    [[nodiscard]] std::optional<PhosphorCompositor::WindowSnapshot>
    windowSnapshot(PhosphorCompositor::WindowId id) const override;
    [[nodiscard]] std::optional<PhosphorCompositor::OutputSnapshot>
    outputSnapshot(PhosphorCompositor::OutputId id) const override;

    [[nodiscard]] QVector<PhosphorCompositor::WindowId> stackingOrder() const override;
    [[nodiscard]] PhosphorCompositor::WindowId findWindowByStableId(const QString& stableId) const override;
    [[nodiscard]] PhosphorCompositor::WindowId activeWindow() const override;
    [[nodiscard]] QPointF cursorPosition() const override;
    [[nodiscard]] QVector<PhosphorCompositor::OutputSnapshot> outputs() const override;
    [[nodiscard]] PhosphorCompositor::OutputId outputAt(const QPointF& point) const override;
    [[nodiscard]] QString currentDesktop(PhosphorCompositor::OutputId outputId) const override;
    [[nodiscard]] QString currentActivity() const override;
    [[nodiscard]] bool isShowingDesktop() const override;

    void applyGeometry(PhosphorCompositor::WindowId id, const QRectF& geometry,
                       PhosphorCompositor::GeometryApplyFlags flags) override;
    void moveToOutput(PhosphorCompositor::WindowId id, PhosphorCompositor::OutputId outputId) override;
    void moveToDesktop(PhosphorCompositor::WindowId id, const QString& desktopId) override;
    void setMaximized(PhosphorCompositor::WindowId id, bool horizontal, bool vertical) override;
    void setFullscreen(PhosphorCompositor::WindowId id, bool fullscreen) override;
    void setKeepAbove(PhosphorCompositor::WindowId id, bool keepAbove) override;
    void setKeepBelow(PhosphorCompositor::WindowId id, bool keepBelow) override;
    void setNoBorder(PhosphorCompositor::WindowId id, bool noBorder) override;
    void activateWindow(PhosphorCompositor::WindowId id) override;
    void raiseWindow(PhosphorCompositor::WindowId id) override;

    [[nodiscard]] std::int64_t monotonicMs() const override;
    [[nodiscard]] PhosphorCompositor::TimerToken scheduleOutputTimer(PhosphorCompositor::OutputId outputId,
                                                                     int delayMs) override;
    void cancelOutputTimer(PhosphorCompositor::TimerToken token) override;
    void requestRepaint(PhosphorCompositor::OutputId outputId) override;

private:
    struct PendingTimer
    {
        PhosphorCompositor::OutputId outputId;
        std::unique_ptr<QTimer> timer;
    };

    template<typename Fn>
    void dispatchToObservers(Fn&& fn);

    [[nodiscard]] static QString toQString(std::string_view sv);
    [[nodiscard]] QString canonicalIdFor(ViewId vid, const ViewCold& vc) const;

    Compositor* m_compositor = nullptr;
    CanonicalIdResolver m_canonicalIdResolver;
    QVector<PhosphorCompositor::IHostObserver*> m_observers;
    std::unordered_map<PhosphorCompositor::TimerToken, PendingTimer> m_timers;
    std::uint64_t m_nextTimerToken = 1;
};

} // namespace Phosphor
