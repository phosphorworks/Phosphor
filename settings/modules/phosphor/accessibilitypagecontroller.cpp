// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "accessibilitypagecontroller.h"

#include "phosphorconfigstore.h"
#include "phosphoripcbridge.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonObject>

#include <algorithm>
#include <cmath>

namespace Phosphor::ControlModule {

namespace {
constexpr double kMinZoom = 1.0;
constexpr double kMaxZoom = 16.0;
constexpr double kMinStep = 0.05;
constexpr double kMaxStep = 4.0;
} // namespace

bool AccessibilityPageController::AccessibilityConfigState::operator==(
    const AccessibilityConfigState& other) const noexcept
{
    return std::abs(zoomFactor - other.zoomFactor) < 1e-3 && std::abs(zoomStep - other.zoomStep) < 1e-3
        && zoomTracking == other.zoomTracking && followPointer == other.followPointer
        && invertColors == other.invertColors && grayscale == other.grayscale && reducedMotion == other.reducedMotion;
}

AccessibilityPageController::AccessibilityPageController(const QString& id, PhosphorConfigStore* store,
                                                         PhosphorIpcBridge* ipc, QObject* parent)
    : PageController(id, parent)
    , m_store(store)
    , m_ipc(ipc)
{
    QString err;
    AccessibilityConfigState initial;
    if (loadFromStore(initial, err)) {
        m_saved = initial;
    }
    m_staged = m_saved;

    if (m_ipc) {
        connect(m_ipc, &PhosphorIpcBridge::connectedChanged, this, [this] {
            Q_EMIT ipcConnectedChanged();
            if (isIpcConnected()) {
                refreshStatus();
            } else {
                ++m_statusGen;
                if (std::abs(m_liveZoomFactor - 1.0) >= 1e-3) {
                    m_liveZoomFactor = 1.0;
                    Q_EMIT liveStatusChanged();
                }
            }
        });
        connect(m_ipc, &PhosphorIpcBridge::eventReceived, this,
                [this](const QString& target, const QString&, const QJsonArray&) {
                    if (target == QLatin1String("accessibility") || target == QLatin1String("config")) {
                        refreshStatus();
                    }
                });
        if (m_ipc->isConnected()) {
            refreshStatus();
        }
    }
}

bool AccessibilityPageController::isIpcConnected() const noexcept
{
    return !m_ipc.isNull() && m_ipc->isConnected();
}

double AccessibilityPageController::liveZoomFactor() const noexcept
{
    return m_liveZoomFactor;
}

double AccessibilityPageController::zoomFactor() const noexcept
{
    return m_staged.zoomFactor;
}

void AccessibilityPageController::setZoomFactor(double factor)
{
    AccessibilityConfigState next = m_staged;
    next.zoomFactor = std::isfinite(factor) ? std::clamp(factor, kMinZoom, kMaxZoom) : 1.0;
    setStaged(next);
}

double AccessibilityPageController::zoomStep() const noexcept
{
    return m_staged.zoomStep;
}

void AccessibilityPageController::setZoomStep(double step)
{
    AccessibilityConfigState next = m_staged;
    next.zoomStep = std::isfinite(step) ? std::clamp(step, kMinStep, kMaxStep) : 0.25;
    setStaged(next);
}

QString AccessibilityPageController::zoomTracking() const
{
    return m_staged.zoomTracking;
}

void AccessibilityPageController::setZoomTracking(const QString& mode)
{
    AccessibilityConfigState next = m_staged;
    next.zoomTracking = normalizeTrackingMode(mode);
    setStaged(next);
}

bool AccessibilityPageController::followPointer() const noexcept
{
    return m_staged.followPointer;
}

void AccessibilityPageController::setFollowPointer(bool follow)
{
    AccessibilityConfigState next = m_staged;
    next.followPointer = follow;
    setStaged(next);
}

bool AccessibilityPageController::invertColors() const noexcept
{
    return m_staged.invertColors;
}

void AccessibilityPageController::setInvertColors(bool invert)
{
    AccessibilityConfigState next = m_staged;
    next.invertColors = invert;
    setStaged(next);
}

bool AccessibilityPageController::grayscale() const noexcept
{
    return m_staged.grayscale;
}

void AccessibilityPageController::setGrayscale(bool enabled)
{
    AccessibilityConfigState next = m_staged;
    next.grayscale = enabled;
    setStaged(next);
}

bool AccessibilityPageController::reducedMotion() const noexcept
{
    return m_staged.reducedMotion;
}

void AccessibilityPageController::setReducedMotion(bool reduced)
{
    AccessibilityConfigState next = m_staged;
    next.reducedMotion = reduced;
    setStaged(next);
}

double AccessibilityPageController::minZoomFactor() const noexcept
{
    return kMinZoom;
}

double AccessibilityPageController::maxZoomFactor() const noexcept
{
    return kMaxZoom;
}

double AccessibilityPageController::minZoomStep() const noexcept
{
    return kMinStep;
}

double AccessibilityPageController::maxZoomStep() const noexcept
{
    return kMaxStep;
}

void AccessibilityPageController::refreshStatus()
{
    if (!isIpcConnected()) {
        return;
    }
    const quint64 gen = ++m_statusGen;
    const QPointer<AccessibilityPageController> guard(this);
    m_ipc->call(QStringLiteral("accessibility"), QStringLiteral("status"), {},
                [guard, gen](const PhosphorIpc::IpcReply& reply) {
                    if (!guard || !guard->isIpcConnected() || gen != guard->m_statusGen || reply.isError()
                        || !reply.result.isObject()) {
                        return;
                    }
                    const QJsonObject obj = reply.result.toObject();
                    const double z = obj.value(QLatin1String("zoom")).toDouble(1.0);
                    const double nextZoom = std::isfinite(z) ? std::clamp(z, kMinZoom, kMaxZoom) : 1.0;
                    if (std::abs(guard->m_liveZoomFactor - nextZoom) >= 1e-3) {
                        guard->m_liveZoomFactor = nextZoom;
                        Q_EMIT guard->liveStatusChanged();
                    }
                });
}

void AccessibilityPageController::resetZoomLive()
{
    if (!isIpcConnected()) {
        return;
    }
    const QPointer<AccessibilityPageController> guard(this);
    m_ipc->call(QStringLiteral("accessibility"), QStringLiteral("resetZoom"), {},
                [guard](const PhosphorIpc::IpcReply&) {
                    if (guard) {
                        guard->refreshStatus();
                    }
                });
}

bool AccessibilityPageController::isDirty() const
{
    return m_dirty;
}

bool AccessibilityPageController::supportsReset() const
{
    return true;
}

void AccessibilityPageController::apply()
{
    if (!m_dirty) {
        Q_EMIT applyResult(true, QString());
        return;
    }
    if (!m_store) {
        Q_EMIT applyResult(false, QCoreApplication::translate("phosphor", "Configuration store is unavailable."));
        return;
    }

    QJsonObject obj;
    QString err;
    if (!m_store->readSectionObject(QStringLiteral("accessibility"), obj, err)) {
        Q_EMIT applyResult(false, err);
        return;
    }
    obj.insert(QLatin1String("zoom"), m_staged.zoomFactor);
    obj.insert(QLatin1String("zoomStep"), m_staged.zoomStep);
    obj.insert(QLatin1String("zoomTracking"), m_staged.zoomTracking);
    obj.insert(QLatin1String("followPointer"), m_staged.followPointer);
    obj.insert(QLatin1String("invertColors"), m_staged.invertColors);
    obj.insert(QLatin1String("grayscale"), m_staged.grayscale);
    obj.insert(QLatin1String("reducedMotion"), m_staged.reducedMotion);

    if (!m_store->writeSectionObject(QStringLiteral("accessibility"), obj, err)) {
        Q_EMIT applyResult(false, err);
        return;
    }

    m_saved = m_staged;
    updateDirty();

    if (isIpcConnected()) {
        m_ipc->call(QStringLiteral("accessibility"), QStringLiteral("setZoom"), {m_saved.zoomFactor}, {});
        m_ipc->call(QStringLiteral("accessibility"), QStringLiteral("setZoomStep"), {m_saved.zoomStep}, {});
        m_ipc->call(QStringLiteral("accessibility"), QStringLiteral("setZoomTracking"), {m_saved.zoomTracking}, {});
        m_ipc->call(QStringLiteral("accessibility"), QStringLiteral("setFollowPointer"), {m_saved.followPointer}, {});
        m_ipc->call(QStringLiteral("accessibility"), QStringLiteral("setInvertColors"), {m_saved.invertColors}, {});
        m_ipc->call(QStringLiteral("accessibility"), QStringLiteral("setGrayscale"), {m_saved.grayscale}, {});
        m_ipc->call(QStringLiteral("accessibility"), QStringLiteral("setReducedMotion"), {m_saved.reducedMotion}, {});
        m_store->scheduleReload(false);
    }

    Q_EMIT applyResult(true, QString());
}

void AccessibilityPageController::discard()
{
    AccessibilityConfigState reloaded;
    QString err;
    if (!loadFromStore(reloaded, err)) {
        Q_EMIT discardResult(false, err);
        return;
    }
    m_saved = reloaded;
    setStaged(m_saved);
    Q_EMIT discardResult(true, QString());
}

void AccessibilityPageController::resetToDefaults()
{
    setStaged(AccessibilityConfigState{});
}

bool AccessibilityPageController::loadFromStore(AccessibilityConfigState& outState, QString& errorOut) const
{
    outState = AccessibilityConfigState{};
    if (!m_store) {
        errorOut = QCoreApplication::translate("phosphor", "Configuration store is unavailable.");
        return false;
    }
    QJsonObject obj;
    if (!m_store->readSectionObject(QStringLiteral("accessibility"), obj, errorOut)) {
        return false;
    }
    if (obj.contains(QLatin1String("zoom"))) {
        const double v = obj.value(QLatin1String("zoom")).toDouble(1.0);
        outState.zoomFactor = std::isfinite(v) ? std::clamp(v, kMinZoom, kMaxZoom) : 1.0;
    }
    if (obj.contains(QLatin1String("zoomStep"))) {
        const double v = obj.value(QLatin1String("zoomStep")).toDouble(0.25);
        outState.zoomStep = std::isfinite(v) ? std::clamp(v, kMinStep, kMaxStep) : 0.25;
    }
    if (obj.contains(QLatin1String("zoomTracking"))) {
        outState.zoomTracking = normalizeTrackingMode(obj.value(QLatin1String("zoomTracking")).toString());
    }
    if (obj.contains(QLatin1String("followPointer"))) {
        outState.followPointer = obj.value(QLatin1String("followPointer")).toBool(true);
    }
    if (obj.contains(QLatin1String("invertColors"))) {
        outState.invertColors = obj.value(QLatin1String("invertColors")).toBool(false);
    }
    if (obj.contains(QLatin1String("grayscale"))) {
        outState.grayscale = obj.value(QLatin1String("grayscale")).toBool(false);
    }
    if (obj.contains(QLatin1String("reducedMotion"))) {
        outState.reducedMotion = obj.value(QLatin1String("reducedMotion")).toBool(false);
    }
    return true;
}

QString AccessibilityPageController::normalizeTrackingMode(const QString& mode)
{
    const QString lower = mode.trimmed().toLower();
    if (lower == QLatin1String("proportional") || lower == QLatin1String("push")
        || lower == QLatin1String("centered")) {
        return lower;
    }
    return QStringLiteral("centered");
}

void AccessibilityPageController::setStaged(const AccessibilityConfigState& next)
{
    if (m_staged == next) {
        updateDirty();
        return;
    }
    m_staged = next;
    updateDirty();
    Q_EMIT valuesChanged();
}

void AccessibilityPageController::updateDirty()
{
    const bool nextDirty = !(m_staged == m_saved);
    if (m_dirty == nextDirty) {
        return;
    }
    m_dirty = nextDirty;
    Q_EMIT dirtyChanged();
}

} // namespace Phosphor::ControlModule
