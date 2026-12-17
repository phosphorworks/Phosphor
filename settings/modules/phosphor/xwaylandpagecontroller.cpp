// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "xwaylandpagecontroller.h"

#include "phosphorconfigstore.h"

#include <QCoreApplication>
#include <QJsonObject>

namespace Phosphor::ControlModule {

XwaylandPageController::XwaylandPageController(const QString& id, PhosphorConfigStore* store, QObject* parent)
    : PageController(id, parent)
    , m_store(store)
{
    QString err;
    XwaylandState initial;
    if (loadFromStore(initial, err)) {
        m_saved = initial;
    }
    m_initialEnabled = m_saved.enabled;
    m_staged = m_saved;
}

bool XwaylandPageController::enabled() const noexcept
{
    return m_staged.enabled;
}

void XwaylandPageController::setEnabled(bool enabled)
{
    XwaylandState next = m_staged;
    next.enabled = enabled;
    setStaged(next);
}

QString XwaylandPageController::scaleMode() const
{
    return m_staged.scaleMode;
}

void XwaylandPageController::setScaleMode(const QString& mode)
{
    XwaylandState next = m_staged;
    next.scaleMode = normalizeScaleMode(mode);
    setStaged(next);
}

bool XwaylandPageController::restartRequired() const noexcept
{
    return m_staged.enabled != m_initialEnabled || m_saved.enabled != m_initialEnabled;
}

bool XwaylandPageController::isDirty() const
{
    return m_dirty;
}

bool XwaylandPageController::supportsReset() const
{
    return true;
}

void XwaylandPageController::apply()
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
    if (!m_store->readSectionObject(QStringLiteral("xwayland"), obj, err)) {
        Q_EMIT applyResult(false, err);
        return;
    }
    obj.insert(QLatin1String("enabled"), m_staged.enabled);
    obj.insert(QLatin1String("scaleMode"), m_staged.scaleMode);

    if (!m_store->writeSectionObject(QStringLiteral("xwayland"), obj, err)) {
        Q_EMIT applyResult(false, err);
        return;
    }

    m_saved = m_staged;
    updateDirty();
    m_store->scheduleReload(false);
    Q_EMIT applyResult(true, QString());
}

void XwaylandPageController::discard()
{
    XwaylandState reloaded;
    QString err;
    if (!loadFromStore(reloaded, err)) {
        Q_EMIT discardResult(false, err);
        return;
    }
    const bool prevRestart = restartRequired();
    const bool stagedChanged = !(m_staged == reloaded);
    m_saved = reloaded;
    setStaged(m_saved);
    if (!stagedChanged && restartRequired() != prevRestart) {
        Q_EMIT valuesChanged();
    }
    Q_EMIT discardResult(true, QString());
}

void XwaylandPageController::resetToDefaults()
{
    setStaged(XwaylandState{});
}

bool XwaylandPageController::loadFromStore(XwaylandState& outState, QString& errorOut) const
{
    outState = XwaylandState{};
    if (!m_store) {
        errorOut = QCoreApplication::translate("phosphor", "Configuration store is unavailable.");
        return false;
    }
    QJsonObject obj;
    if (!m_store->readSectionObject(QStringLiteral("xwayland"), obj, errorOut)) {
        return false;
    }
    if (obj.contains(QLatin1String("enabled"))) {
        outState.enabled = obj.value(QLatin1String("enabled")).toBool(true);
    }
    if (obj.contains(QLatin1String("scaleMode"))) {
        outState.scaleMode = normalizeScaleMode(obj.value(QLatin1String("scaleMode")).toString());
    }
    return true;
}

QString XwaylandPageController::normalizeScaleMode(const QString& mode)
{
    const QString lower = mode.trimmed().toLower();
    if (lower == QLatin1String("compositor") || lower == QLatin1String("compositor-scale")
        || lower == QLatin1String("system")) {
        return QStringLiteral("compositor");
    }
    if (lower == QLatin1String("unscaled") || lower == QLatin1String("zero") || lower == QLatin1String("zero-scaling")
        || lower == QLatin1String("none")) {
        return QStringLiteral("unscaled");
    }
    return QStringLiteral("app");
}

void XwaylandPageController::setStaged(const XwaylandState& next)
{
    if (m_staged == next) {
        updateDirty();
        return;
    }
    m_staged = next;
    updateDirty();
    Q_EMIT valuesChanged();
}

void XwaylandPageController::updateDirty()
{
    const bool nextDirty = !(m_staged == m_saved);
    if (m_dirty == nextDirty) {
        return;
    }
    m_dirty = nextDirty;
    Q_EMIT dirtyChanged();
}

} // namespace Phosphor::ControlModule
