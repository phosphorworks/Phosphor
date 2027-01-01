// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "graphicsdomain.h"

#include "jsonedit.h"
#include "phosphorconfigstore.h"
#include "writablevalues.h"

#include <config/ConfigKeys.h>

#include <QCoreApplication>
#include <QJsonObject>

#include <utility>

namespace Phosphor::ControlModule {

namespace {

QString normalizeScaleMode(const QString& mode)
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

QString normalizeCursorPolicy(const QString& policy)
{
    const QString lower = policy.trimmed().toLower();
    return lower == QLatin1String("software") || lower == QLatin1String("force-software")
            || lower == QLatin1String("force_software")
        ? QStringLiteral("software")
        : QStringLiteral("auto");
}

/// A setting with its default does not go into the file.
template<typename Value>
void write(QJsonObject& section, QLatin1StringView key, const Value& value, const Value& defaultValue)
{
    if (value == defaultValue) {
        section.remove(key);
    } else {
        section.insert(key, value);
    }
}

} // namespace

GraphicsDomain::GraphicsDomain(PhosphorConfigStore* store, QVariantList graphicsCards, QObject* parent)
    : StagingDomain(parent)
    , m_store(store)
    , m_graphicsCards(std::move(graphicsCards))
    , m_defaults(writableValues(*this, staticMetaObject))
{
    QString error;
    if (State initial; loadFromStore(initial, error)) {
        m_saved = initial;
    }
    m_staged = m_saved;
}

bool GraphicsDomain::xwaylandEnabled() const noexcept
{
    return m_staged.xwaylandEnabled;
}

void GraphicsDomain::setXwaylandEnabled(bool isEnabled)
{
    stage(&State::xwaylandEnabled, isEnabled);
}

QString GraphicsDomain::xwaylandScaleMode() const
{
    return m_staged.xwaylandScaleMode;
}

void GraphicsDomain::setXwaylandScaleMode(const QString& mode)
{
    stage(&State::xwaylandScaleMode, normalizeScaleMode(mode));
}

QString GraphicsDomain::primaryGpu() const
{
    return m_staged.primaryGpu;
}

void GraphicsDomain::setPrimaryGpu(const QString& path)
{
    stage(&State::primaryGpu, path.trimmed());
}

bool GraphicsDomain::explicitSync() const noexcept
{
    return m_staged.explicitSync;
}

void GraphicsDomain::setExplicitSync(bool isOn)
{
    stage(&State::explicitSync, isOn);
}

QString GraphicsDomain::cursorHardwarePolicy() const
{
    return m_staged.cursorHardwarePolicy;
}

void GraphicsDomain::setCursorHardwarePolicy(const QString& policy)
{
    stage(&State::cursorHardwarePolicy, normalizeCursorPolicy(policy));
}

QVariantList GraphicsDomain::graphicsCards() const
{
    return m_graphicsCards;
}

QVariantMap GraphicsDomain::defaults() const
{
    return m_defaults;
}

bool GraphicsDomain::isDirty() const
{
    return m_staged != m_saved;
}

bool GraphicsDomain::supportsReset() const
{
    return true;
}

void GraphicsDomain::apply()
{
    if (!isDirty()) {
        Q_EMIT applyResult(true, QString());
        return;
    }
    if (!m_store) {
        Q_EMIT applyResult(false, QCoreApplication::translate("phosphor", "Configuration store is unavailable."));
        return;
    }
    const auto writer = [](const State& state) {
        return [&state](QJsonObject& root) {
            const State defaults;
            QJsonObject xwayland = root.value(QLatin1StringView("xwayland")).toObject();
            write(xwayland, QLatin1StringView("enabled"), state.xwaylandEnabled, defaults.xwaylandEnabled);
            write(xwayland, QLatin1StringView("scaleMode"), state.xwaylandScaleMode, defaults.xwaylandScaleMode);
            setSection(root, QLatin1StringView("xwayland"), xwayland);

            QJsonObject render = root.value(QLatin1StringView("render")).toObject();
            write(render, QLatin1StringView("primaryGpu"), state.primaryGpu, defaults.primaryGpu);
            write(render, QLatin1StringView("explicitSync"), state.explicitSync, defaults.explicitSync);
            setSection(root, QLatin1StringView("render"), render);

            QJsonObject cursor = root.value(QLatin1StringView("cursor")).toObject();
            write(cursor, QLatin1StringView("hardwarePolicy"), state.cursorHardwarePolicy,
                  defaults.cursorHardwarePolicy);
            setSection(root, QLatin1StringView("cursor"), cursor);
        };
    };
    QString error;
    if (!m_store->saveChanges(writer(m_saved), writer(m_staged), QStringLiteral("render"), error)) {
        Q_EMIT applyResult(false, error);
        return;
    }
    setState(m_staged, m_staged);
    Q_EMIT applyResult(true, QString());
}

void GraphicsDomain::discard()
{
    State reloaded;
    QString error;
    if (!loadFromStore(reloaded, error)) {
        Q_EMIT discardResult(false, error);
        return;
    }
    setState(reloaded, reloaded);
    Q_EMIT discardResult(true, QString());
}

void GraphicsDomain::resetToDefaults()
{
    setState(m_saved, State{});
}

bool GraphicsDomain::loadFromStore(State& outState, QString& errorOut) const
{
    if (!m_store) {
        errorOut = QCoreApplication::translate("phosphor", "Configuration store is unavailable.");
        return false;
    }
    QJsonObject file;
    if (!m_store->readRoot(file, errorOut)) {
        return false;
    }
    const QJsonObject root = withOneSpelling(file);
    const QJsonObject xwayland = root.value(QLatin1StringView("xwayland")).toObject();
    const QJsonObject render = root.value(QLatin1StringView("render")).toObject();
    const QJsonObject cursor = root.value(QLatin1StringView("cursor")).toObject();
    outState.xwaylandEnabled = xwayland.value(QLatin1StringView("enabled")).toBool(true);
    outState.xwaylandScaleMode = normalizeScaleMode(xwayland.value(QLatin1StringView("scaleMode")).toString());
    outState.primaryGpu = render.value(QLatin1StringView("primaryGpu")).toString().trimmed();
    outState.explicitSync = render.value(QLatin1StringView("explicitSync")).toBool(true);
    outState.cursorHardwarePolicy = normalizeCursorPolicy(cursor.value(QLatin1StringView("hardwarePolicy")).toString());
    return true;
}

void GraphicsDomain::setState(const State& saved, const State& staged)
{
    const bool wasDirty = isDirty();
    const bool isChanged = m_staged != staged;
    // The arguments can be the members themselves.
    const State nextStaged = staged;
    m_saved = saved;
    m_staged = nextStaged;
    if (isDirty() != wasDirty) {
        Q_EMIT dirtyChanged();
    }
    if (isChanged) {
        Q_EMIT valuesChanged();
    }
}

} // namespace Phosphor::ControlModule
