// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <ipc/AccessibilityIpcTarget.h>

#include <core/Compositor.h>

#include <PhosphorIpc/IpcRouter.h>

#include <QJsonArray>
#include <QJsonObject>

#include <cmath>

namespace Phosphor {

AccessibilityIpcTarget::AccessibilityIpcTarget(Compositor* compositor, PhosphorIpc::IpcRouter* router, QObject* parent)
    : QObject(parent)
    , IpcTargetContext(compositor)
    , m_router(router)
    , m_changed(
          this,
          [this]() {
              QVariantMap state = describeFilters();
              if (state.value(QStringLiteral("followPointer")).toBool()
                  && m_compositor->accessibilityState().isZoomed()) {
                  // Each motion of the pointer can move it.
                  state.remove(QStringLiteral("centerX"));
                  state.remove(QStringLiteral("centerY"));
              }
              return state;
          },
          [this](const QVariantMap&, const QVariantMap&) {
              const QVariantMap now = status();
              Q_EMIT changed(now);
              if (m_router) {
                  m_router->broadcastEvent(QStringLiteral("accessibility"), QStringLiteral("changed"),
                                           QJsonArray{QJsonObject::fromVariantMap(now)});
              }
          })
{
    if (m_compositor) {
        AccessibilityObserver obs;
        obs.userData = this;
        obs.onAccessibilityChanged = &AccessibilityIpcTarget::handleAccessibilityChanged;
        m_compositor->setAccessibilityObserver(obs);
    }
}

AccessibilityIpcTarget::~AccessibilityIpcTarget()
{
    if (m_compositor) {
        m_compositor->setAccessibilityObserver(AccessibilityObserver{});
    }
}

void AccessibilityIpcTarget::handleAccessibilityChanged(void* userData, const AccessibilityState& /*state*/)
{
    static_cast<AccessibilityIpcTarget*>(userData)->m_changed.check();
}

QVariantMap AccessibilityIpcTarget::describeFilters() const
{
    QVariantMap out;
    if (!m_compositor) {
        return out;
    }
    const AccessibilityState& st = m_compositor->accessibilityState();
    out.insert(QStringLiteral("zoom"), static_cast<double>(st.zoomFactor));
    out.insert(QStringLiteral("zoomStep"), static_cast<double>(st.zoomStep));
    out.insert(QStringLiteral("zoomTracking"), QString::fromLatin1(zoomTrackingModeName(st.trackingMode)));
    out.insert(QStringLiteral("followPointer"), st.followPointer);
    out.insert(QStringLiteral("centerX"), static_cast<double>(st.centerX));
    out.insert(QStringLiteral("centerY"), static_cast<double>(st.centerY));
    out.insert(QStringLiteral("invertColors"), st.invertColors);
    out.insert(QStringLiteral("grayscale"), st.grayscale);
    out.insert(QStringLiteral("reducedMotion"), st.reducedMotion);
    out.insert(QStringLiteral("activePostPass"), st.hasPostPass());
    return out;
}

QVariantMap AccessibilityIpcTarget::status()
{
    if (!requireCompositor()) {
        return {};
    }
    QVariantMap out = describeFilters();
    out.insert(QStringLiteral("inputMethodBound"), m_compositor->textInputMethod().hasActiveInputMethod());
    out.insert(QStringLiteral("inputMethodActive"), m_compositor->textInputMethod().isInputMethodActive());
    out.insert(QStringLiteral("inputPopupCount"), static_cast<int>(m_compositor->textInputMethod().popupCount()));
    return out;
}

bool AccessibilityIpcTarget::setZoom(double factor)
{
    if (!requireCompositor()) {
        return false;
    }
    if (!std::isfinite(factor) || factor < static_cast<double>(kMinZoomFactor)
        || factor > static_cast<double>(kMaxZoomFactor)) {
        failArgument(QLatin1StringView("factor"), QStringLiteral("Zoom factor must be between 1.0 and 16.0"));
        return false;
    }
    m_compositor->setZoomFactor(static_cast<float>(factor));
    return true;
}

bool AccessibilityIpcTarget::zoomIn()
{
    if (!requireCompositor()) {
        return false;
    }
    m_compositor->zoomIn();
    return true;
}

bool AccessibilityIpcTarget::zoomOut()
{
    if (!requireCompositor()) {
        return false;
    }
    m_compositor->zoomOut();
    return true;
}

bool AccessibilityIpcTarget::resetZoom()
{
    if (!requireCompositor()) {
        return false;
    }
    m_compositor->resetZoom();
    return true;
}

bool AccessibilityIpcTarget::setZoomStep(double step)
{
    if (!requireCompositor()) {
        return false;
    }
    if (!std::isfinite(step) || step < kMinZoomStepDouble || step > static_cast<double>(kMaxZoomStep)) {
        failArgument(QLatin1StringView("step"), QStringLiteral("Zoom step must be between 0.05 and 4.0"));
        return false;
    }
    m_compositor->setZoomStep(static_cast<float>(step));
    return true;
}

bool AccessibilityIpcTarget::setZoomTracking(const QString& mode)
{
    if (!requireCompositor()) {
        return false;
    }
    const auto parsed = parseZoomTrackingMode(mode.trimmed().toStdString());
    if (!parsed) {
        failArgument(QLatin1StringView("mode"),
                     QStringLiteral("Zoom tracking mode must be centered, proportional, or push"));
        return false;
    }
    m_compositor->setZoomTrackingMode(*parsed);
    return true;
}

bool AccessibilityIpcTarget::setZoomCenter(double centerX, double centerY)
{
    if (!requireCompositor()) {
        return false;
    }
    if (!std::isfinite(centerX) || !std::isfinite(centerY) || centerX < 0.0 || centerX > 1.0 || centerY < 0.0
        || centerY > 1.0) {
        failArgument(
            QLatin1StringView(std::isfinite(centerX) && centerX >= 0.0 && centerX <= 1.0 ? "centerY" : "centerX"),
            QStringLiteral("Zoom center coordinates must be between 0.0 and 1.0"));
        return false;
    }
    m_compositor->setZoomCenter(static_cast<float>(centerX), static_cast<float>(centerY));
    return true;
}

bool AccessibilityIpcTarget::setFollowPointer(bool follow)
{
    if (!requireCompositor()) {
        return false;
    }
    m_compositor->setZoomFollowPointer(follow);
    return true;
}

bool AccessibilityIpcTarget::setInvertColors(bool enabled)
{
    if (!requireCompositor()) {
        return false;
    }
    m_compositor->setInvertColors(enabled);
    return true;
}

bool AccessibilityIpcTarget::setGrayscale(bool enabled)
{
    if (!requireCompositor()) {
        return false;
    }
    m_compositor->setGrayscale(enabled);
    return true;
}

bool AccessibilityIpcTarget::setReducedMotion(bool enabled)
{
    if (!requireCompositor()) {
        return false;
    }
    m_compositor->setReducedMotion(enabled);
    return true;
}

} // namespace Phosphor
