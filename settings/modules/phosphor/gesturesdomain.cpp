// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "gesturesdomain.h"

#include "bindspagecontroller.h"
#include "jsonedit.h"
#include "phosphorconfigstore.h"
#include "writablevalues.h"

#include <QCoreApplication>
#include <QJsonObject>
#include <QRegularExpression>
#include <QStringList>

#include <algorithm>
#include <cmath>

namespace Phosphor::ControlModule {

namespace {

QString normalizeSwipeAction(const QString& raw, const QString& fallback)
{
    const QString s = raw.trimmed().toLower();
    if (s == QLatin1String("none") || s == QLatin1String("off")) {
        return QStringLiteral("none");
    }
    if (s == QLatin1String("workspace-switch") || s == QLatin1String("workspace_switch")
        || s == QLatin1String("workspace")) {
        return QStringLiteral("workspace-switch");
    }
    if (s == QLatin1String("overview")) {
        return QStringLiteral("overview");
    }
    if (s == QLatin1String("scrolling-pan") || s == QLatin1String("scrolling_pan") || s == QLatin1String("pan")) {
        return QStringLiteral("scrolling-pan");
    }
    return fallback;
}

QString normalizeHotCornerAction(const QString& raw, const QString& fallback)
{
    const QString s = raw.trimmed().toLower();
    if (s == QLatin1String("none") || s == QLatin1String("off")) {
        return QStringLiteral("none");
    }
    if (s == QLatin1String("overview")) {
        return QStringLiteral("overview");
    }
    if (s == QLatin1String("workspace-next") || s == QLatin1String("workspace_next")) {
        return QStringLiteral("workspace-next");
    }
    if (s == QLatin1String("workspace-prev") || s == QLatin1String("workspace_prev")) {
        return QStringLiteral("workspace-prev");
    }
    if (s == QLatin1String("lock")) {
        return QStringLiteral("lock");
    }
    if (s == QLatin1String("close")) {
        return QStringLiteral("close");
    }
    return fallback;
}

/// The gesture in the form that the compositor reads (parseGestureSpec), or an empty string.
QString normalizeGesture(const QString& raw)
{
    static const QRegularExpression form(QStringLiteral("^(swipe:[2-5]:(left|right|up|down)|pinch:[2-5]:(in|out))$"));
    QString s = raw.toLower();
    s.remove(QLatin1Char(' '));
    s.replace(QLatin1String("inward"), QLatin1String("in"));
    s.replace(QLatin1String("outward"), QLatin1String("out"));
    return form.match(s).hasMatch() ? s : QString();
}

QString gestureOf(const QJsonValue& binding)
{
    return normalizeGesture(binding.toObject().value(QLatin1String("gesture")).toString());
}

QString gestureText(const QString& gesture)
{
    const QStringList parts = gesture.split(QLatin1Char(':'));
    if (parts.size() != 3) {
        return gesture;
    }
    const QString& way = parts.at(2);
    const int fingers = parts.at(1).toInt();
    if (way == QLatin1String("in")) {
        return QCoreApplication::translate("phosphor", "Pinch in with %n fingers", nullptr, fingers);
    }
    if (way == QLatin1String("out")) {
        return QCoreApplication::translate("phosphor", "Pinch out with %n fingers", nullptr, fingers);
    }
    if (way == QLatin1String("left")) {
        return QCoreApplication::translate("phosphor", "Swipe left with %n fingers", nullptr, fingers);
    }
    if (way == QLatin1String("right")) {
        return QCoreApplication::translate("phosphor", "Swipe right with %n fingers", nullptr, fingers);
    }
    if (way == QLatin1String("up")) {
        return QCoreApplication::translate("phosphor", "Swipe up with %n fingers", nullptr, fingers);
    }
    return QCoreApplication::translate("phosphor", "Swipe down with %n fingers", nullptr, fingers);
}

} // namespace

GesturesDomain::GesturesDomain(PhosphorConfigStore* store, QObject* parent)
    : StagingDomain(parent)
    , m_store(store)
    , m_defaults(writableValues(*this, staticMetaObject))
{
    QString err;
    State initial;
    if (loadFromStore(initial, err)) {
        m_saved = initial;
    }
    m_staged = m_saved;
}

QString GesturesDomain::swipe3Horizontal() const
{
    return m_staged.swipe3Horizontal;
}

void GesturesDomain::setSwipe3Horizontal(const QString& value)
{
    const QString norm = normalizeSwipeAction(value, m_staged.swipe3Horizontal);
    if (m_staged.swipe3Horizontal == norm) {
        return;
    }
    m_staged.swipe3Horizontal = norm;
    updateDirty();
    Q_EMIT stateChanged();
}

QString GesturesDomain::swipe3Vertical() const
{
    return m_staged.swipe3Vertical;
}

void GesturesDomain::setSwipe3Vertical(const QString& value)
{
    const QString norm = normalizeSwipeAction(value, m_staged.swipe3Vertical);
    if (m_staged.swipe3Vertical == norm) {
        return;
    }
    m_staged.swipe3Vertical = norm;
    updateDirty();
    Q_EMIT stateChanged();
}

QString GesturesDomain::swipe4Horizontal() const
{
    return m_staged.swipe4Horizontal;
}

void GesturesDomain::setSwipe4Horizontal(const QString& value)
{
    const QString norm = normalizeSwipeAction(value, m_staged.swipe4Horizontal);
    if (m_staged.swipe4Horizontal == norm) {
        return;
    }
    m_staged.swipe4Horizontal = norm;
    updateDirty();
    Q_EMIT stateChanged();
}

QString GesturesDomain::swipe4Vertical() const
{
    return m_staged.swipe4Vertical;
}

void GesturesDomain::setSwipe4Vertical(const QString& value)
{
    const QString norm = normalizeSwipeAction(value, m_staged.swipe4Vertical);
    if (m_staged.swipe4Vertical == norm) {
        return;
    }
    m_staged.swipe4Vertical = norm;
    updateDirty();
    Q_EMIT stateChanged();
}

QVariantList GesturesDomain::bindings() const
{
    const QVariantList actions = availableActions();
    QVariantList out;
    for (const QJsonValue& value : m_staged.bindings) {
        const QJsonObject entry = value.toObject();
        const QString action = entry.value(QLatin1String("action")).toString().trimmed();
        QString target = action;
        for (const QVariant& option : actions) {
            const QVariantMap map = option.toMap();
            if (map.value(QStringLiteral("value")).toString() == action) {
                target = map.value(QStringLiteral("text")).toString();
            }
        }
        if (action.isEmpty()) {
            const QJsonValue command = entry.value(QLatin1String("command"));
            target = command.isArray() ? command.toVariant().toStringList().join(QLatin1Char(' ')) : command.toString();
        }
        const QString gesture = entry.value(QLatin1String("gesture")).toString();
        out.append(QVariantMap{
            {QStringLiteral("gesture"), gesture},
            {QStringLiteral("text"), gestureText(normalizeGesture(gesture))},
            {QStringLiteral("target"), target},
        });
    }
    return out;
}

QVariantList GesturesDomain::availableActions() const
{
    return BindsPageController::actionOptions();
}

QVariantList GesturesDomain::availableGestures() const
{
    QVariantList gestures;
    const auto add = [&gestures](QLatin1StringView way, int fewest) {
        for (int fingers = fewest; fingers <= 5; ++fingers) {
            const QString gesture = QString(way).arg(fingers);
            gestures.append(
                QVariantMap{{QStringLiteral("value"), gesture}, {QStringLiteral("text"), gestureText(gesture)}});
        }
    };
    add(QLatin1StringView("pinch:%1:in"), 2);
    add(QLatin1StringView("pinch:%1:out"), 2);
    // The input library reports two fingers that move as scrolling, not as a swipe.
    add(QLatin1StringView("swipe:%1:left"), 3);
    add(QLatin1StringView("swipe:%1:right"), 3);
    add(QLatin1StringView("swipe:%1:up"), 3);
    add(QLatin1StringView("swipe:%1:down"), 3);
    return gestures;
}

bool GesturesDomain::setBinding(const QString& gesture, const QString& action)
{
    const QString spec = normalizeGesture(gesture);
    if (spec.isEmpty() || !BindsPageController::isValidCompositorAction(action)) {
        return false;
    }
    const QJsonObject entry{{QLatin1String("gesture"), spec}, {QLatin1String("action"), action}};
    QJsonArray next;
    bool placed = false;
    for (const QJsonValue& value : m_staged.bindings) {
        if (normalizeGesture(value.toObject().value(QLatin1String("gesture")).toString()) != spec) {
            next.append(value);
        } else if (!placed) {
            // The ID and the keys that the page does not know stay.
            QJsonObject changed = value.toObject();
            changed.remove(QLatin1String("command"));
            for (auto it = entry.begin(); it != entry.end(); ++it) {
                changed.insert(it.key(), it.value());
            }
            next.append(changed);
            placed = true;
        }
    }
    if (!placed) {
        next.append(entry);
    }
    if (next != m_staged.bindings) {
        m_staged.bindings = next;
        updateDirty();
        Q_EMIT stateChanged();
    }
    return true;
}

bool GesturesDomain::removeBinding(int index)
{
    if (index < 0 || index >= m_staged.bindings.size()) {
        return false;
    }
    m_staged.bindings.removeAt(index);
    updateDirty();
    Q_EMIT stateChanged();
    return true;
}

int GesturesDomain::swipeDistancePx() const noexcept
{
    return m_staged.swipeDistancePx;
}

void GesturesDomain::setSwipeDistancePx(int value)
{
    const int clamped = std::clamp(value, 40, 400);
    if (m_staged.swipeDistancePx == clamped) {
        return;
    }
    m_staged.swipeDistancePx = clamped;
    updateDirty();
    Q_EMIT stateChanged();
}

bool GesturesDomain::invertHorizontal() const noexcept
{
    return m_staged.invertHorizontal;
}

void GesturesDomain::setInvertHorizontal(bool value)
{
    if (m_staged.invertHorizontal == value) {
        return;
    }
    m_staged.invertHorizontal = value;
    updateDirty();
    Q_EMIT stateChanged();
}

bool GesturesDomain::invertVertical() const noexcept
{
    return m_staged.invertVertical;
}

void GesturesDomain::setInvertVertical(bool value)
{
    if (m_staged.invertVertical == value) {
        return;
    }
    m_staged.invertVertical = value;
    updateDirty();
    Q_EMIT stateChanged();
}

bool GesturesDomain::dndEdgeWorkspaceSwitch() const noexcept
{
    return m_staged.dndEdgeWorkspaceSwitch;
}

void GesturesDomain::setDndEdgeWorkspaceSwitch(bool value)
{
    if (m_staged.dndEdgeWorkspaceSwitch == value) {
        return;
    }
    m_staged.dndEdgeWorkspaceSwitch = value;
    updateDirty();
    Q_EMIT stateChanged();
}

int GesturesDomain::dndEdgeDelayMs() const noexcept
{
    return m_staged.dndEdgeDelayMs;
}

void GesturesDomain::setDndEdgeDelayMs(int value)
{
    const int clamped = std::clamp(value, 100, 2000);
    if (m_staged.dndEdgeDelayMs == clamped) {
        return;
    }
    m_staged.dndEdgeDelayMs = clamped;
    updateDirty();
    Q_EMIT stateChanged();
}

QString GesturesDomain::topLeft() const
{
    return m_staged.topLeft;
}

void GesturesDomain::setTopLeft(const QString& value)
{
    const QString norm = normalizeHotCornerAction(value, m_staged.topLeft);
    if (m_staged.topLeft == norm) {
        return;
    }
    m_staged.topLeft = norm;
    updateDirty();
    Q_EMIT stateChanged();
}

QString GesturesDomain::topRight() const
{
    return m_staged.topRight;
}

void GesturesDomain::setTopRight(const QString& value)
{
    const QString norm = normalizeHotCornerAction(value, m_staged.topRight);
    if (m_staged.topRight == norm) {
        return;
    }
    m_staged.topRight = norm;
    updateDirty();
    Q_EMIT stateChanged();
}

QString GesturesDomain::bottomLeft() const
{
    return m_staged.bottomLeft;
}

void GesturesDomain::setBottomLeft(const QString& value)
{
    const QString norm = normalizeHotCornerAction(value, m_staged.bottomLeft);
    if (m_staged.bottomLeft == norm) {
        return;
    }
    m_staged.bottomLeft = norm;
    updateDirty();
    Q_EMIT stateChanged();
}

QString GesturesDomain::bottomRight() const
{
    return m_staged.bottomRight;
}

void GesturesDomain::setBottomRight(const QString& value)
{
    const QString norm = normalizeHotCornerAction(value, m_staged.bottomRight);
    if (m_staged.bottomRight == norm) {
        return;
    }
    m_staged.bottomRight = norm;
    updateDirty();
    Q_EMIT stateChanged();
}

QString GesturesDomain::edgeTop() const
{
    return m_staged.edgeTop;
}

void GesturesDomain::setEdgeTop(const QString& value)
{
    const QString norm = normalizeHotCornerAction(value, m_staged.edgeTop);
    if (m_staged.edgeTop == norm) {
        return;
    }
    m_staged.edgeTop = norm;
    updateDirty();
    Q_EMIT stateChanged();
}

QString GesturesDomain::edgeBottom() const
{
    return m_staged.edgeBottom;
}

void GesturesDomain::setEdgeBottom(const QString& value)
{
    const QString norm = normalizeHotCornerAction(value, m_staged.edgeBottom);
    if (m_staged.edgeBottom == norm) {
        return;
    }
    m_staged.edgeBottom = norm;
    updateDirty();
    Q_EMIT stateChanged();
}

QString GesturesDomain::edgeLeft() const
{
    return m_staged.edgeLeft;
}

void GesturesDomain::setEdgeLeft(const QString& value)
{
    const QString norm = normalizeHotCornerAction(value, m_staged.edgeLeft);
    if (m_staged.edgeLeft == norm) {
        return;
    }
    m_staged.edgeLeft = norm;
    updateDirty();
    Q_EMIT stateChanged();
}

QString GesturesDomain::edgeRight() const
{
    return m_staged.edgeRight;
}

void GesturesDomain::setEdgeRight(const QString& value)
{
    const QString norm = normalizeHotCornerAction(value, m_staged.edgeRight);
    if (m_staged.edgeRight == norm) {
        return;
    }
    m_staged.edgeRight = norm;
    updateDirty();
    Q_EMIT stateChanged();
}

int GesturesDomain::hotCornerDelayMs() const noexcept
{
    return m_staged.hotCornerDelayMs;
}

void GesturesDomain::setHotCornerDelayMs(int value)
{
    const int clamped = std::clamp(value, 0, 2000);
    if (m_staged.hotCornerDelayMs == clamped) {
        return;
    }
    m_staged.hotCornerDelayMs = clamped;
    updateDirty();
    Q_EMIT stateChanged();
}

int GesturesDomain::hotCornerBarrierPx() const noexcept
{
    return m_staged.hotCornerBarrierPx;
}

void GesturesDomain::setHotCornerBarrierPx(int value)
{
    const int clamped = std::clamp(value, 0, 64);
    if (m_staged.hotCornerBarrierPx == clamped) {
        return;
    }
    m_staged.hotCornerBarrierPx = clamped;
    updateDirty();
    Q_EMIT stateChanged();
}

QVariantMap GesturesDomain::defaults() const
{
    return m_defaults;
}

bool GesturesDomain::isDirty() const
{
    return m_dirty;
}

bool GesturesDomain::supportsReset() const
{
    return true;
}

void GesturesDomain::apply()
{
    if (!m_dirty) {
        Q_EMIT applyResult(true, QString());
        return;
    }
    if (!m_store) {
        Q_EMIT applyResult(false, QCoreApplication::translate("phosphor", "Configuration store is unavailable."));
        return;
    }

    QString err;
    const auto write = [this](const State& state, QJsonObject& obj) {
        const State defaults{};
        auto setOrRemoveStr = [&](QLatin1String key, const QString& val, const QString& defVal) {
            if (val == defVal) {
                obj.remove(key);
            } else {
                obj.insert(key, val);
            }
        };
        auto setOrRemoveInt = [&](QLatin1String key, int val, int defVal) {
            if (val == defVal) {
                obj.remove(key);
            } else {
                obj.insert(key, val);
            }
        };
        auto setOrRemoveBool = [&](QLatin1String key, bool val, bool defVal) {
            if (val == defVal) {
                obj.remove(key);
            } else {
                obj.insert(key, val);
            }
        };

        setOrRemoveStr(QLatin1String("swipe3Horizontal"), state.swipe3Horizontal, defaults.swipe3Horizontal);
        setOrRemoveStr(QLatin1String("swipe3Vertical"), state.swipe3Vertical, defaults.swipe3Vertical);
        setOrRemoveStr(QLatin1String("swipe4Horizontal"), state.swipe4Horizontal, defaults.swipe4Horizontal);
        setOrRemoveStr(QLatin1String("swipe4Vertical"), state.swipe4Vertical, defaults.swipe4Vertical);
        setOrRemoveInt(QLatin1String("swipeDistancePx"), state.swipeDistancePx, defaults.swipeDistancePx);
        setOrRemoveBool(QLatin1String("invertHorizontal"), state.invertHorizontal, defaults.invertHorizontal);
        setOrRemoveBool(QLatin1String("invertVertical"), state.invertVertical, defaults.invertVertical);
        setOrRemoveBool(QLatin1String("dndEdgeWorkspaceSwitch"), state.dndEdgeWorkspaceSwitch,
                        defaults.dndEdgeWorkspaceSwitch);
        setOrRemoveInt(QLatin1String("dndEdgeDelayMs"), state.dndEdgeDelayMs, defaults.dndEdgeDelayMs);
        setOrRemoveInt(QLatin1String("hotCornerDelayMs"), state.hotCornerDelayMs, defaults.hotCornerDelayMs);
        setOrRemoveInt(QLatin1String("hotCornerBarrierPx"), state.hotCornerBarrierPx, defaults.hotCornerBarrierPx);

        const QJsonArray bindings = withEntries(
            obj.value(QLatin1String("bindings")).toArray(), m_saved.bindings, state.bindings,
            [](const QJsonValue&) {
                return true;
            },
            &gestureOf,
            [](const QJsonValue& inFile, const QJsonValue& shownOne, const QJsonValue& editedOne) {
                const QLatin1StringView actionKey("action");
                QJsonObject binding = withUserChanges(inFile, shownOne, editedOne).toObject();
                // A binding has an action or a command.
                if (binding.value(actionKey) != inFile.toObject().value(actionKey)) {
                    binding.remove(QLatin1StringView("command"));
                }
                return QJsonValue(binding);
            });
        if (bindings.isEmpty()) {
            obj.remove(QLatin1String("bindings"));
        } else {
            obj.insert(QLatin1String("bindings"), bindings);
        }

        QJsonObject hc = obj.value(QLatin1String("hotCorners")).toObject();
        auto setCorner = [&](QLatin1String key, const QString& val, const QString& defVal) {
            obj.remove(key);
            if (val == defVal) {
                hc.remove(key);
            } else {
                hc.insert(key, val);
            }
        };
        setCorner(QLatin1String("topLeft"), state.topLeft, defaults.topLeft);
        setCorner(QLatin1String("topRight"), state.topRight, defaults.topRight);
        setCorner(QLatin1String("bottomLeft"), state.bottomLeft, defaults.bottomLeft);
        setCorner(QLatin1String("bottomRight"), state.bottomRight, defaults.bottomRight);
        if (hc.isEmpty()) {
            obj.remove(QLatin1String("hotCorners"));
        } else {
            obj.insert(QLatin1String("hotCorners"), hc);
        }

        QJsonObject se = obj.value(QLatin1String("screenEdges")).toObject();
        auto setEdge = [&](QLatin1String key, QLatin1String flatKey, const QString& val, const QString& defVal) {
            obj.remove(flatKey);
            se.remove(flatKey);
            if (val == defVal) {
                se.remove(key);
            } else {
                se.insert(key, val);
            }
        };
        setEdge(QLatin1String("top"), QLatin1String("edgeTop"), state.edgeTop, defaults.edgeTop);
        setEdge(QLatin1String("bottom"), QLatin1String("edgeBottom"), state.edgeBottom, defaults.edgeBottom);
        setEdge(QLatin1String("left"), QLatin1String("edgeLeft"), state.edgeLeft, defaults.edgeLeft);
        setEdge(QLatin1String("right"), QLatin1String("edgeRight"), state.edgeRight, defaults.edgeRight);
        if (se.isEmpty()) {
            obj.remove(QLatin1String("screenEdges"));
        } else {
            obj.insert(QLatin1String("screenEdges"), se);
        }
    };
    const bool ok = m_store->saveSection(QStringLiteral("gestures"), m_saved, m_staged, write, err);

    if (!ok) {
        Q_EMIT applyResult(false, err);
        return;
    }

    // The file can have gestures that came after the page read it.
    State reloaded;
    if (!loadFromStore(reloaded, err)) {
        reloaded = m_staged;
    }
    const bool isChanged = !(m_staged == reloaded);
    m_saved = reloaded;
    m_staged = m_saved;
    updateDirty();
    if (isChanged) {
        Q_EMIT stateChanged();
    }
    Q_EMIT applyResult(true, QString());
}

void GesturesDomain::discard()
{
    State reloaded;
    QString err;
    if (!loadFromStore(reloaded, err)) {
        Q_EMIT discardResult(false, err);
        return;
    }
    const bool changed = !(m_staged == reloaded);
    m_saved = reloaded;
    m_staged = m_saved;
    updateDirty();
    if (changed) {
        Q_EMIT stateChanged();
    }
    Q_EMIT discardResult(true, QString());
}

void GesturesDomain::resetToDefaults()
{
    const State defaults{};
    if (m_staged == defaults) {
        return;
    }
    m_staged = defaults;
    updateDirty();
    Q_EMIT stateChanged();
}

bool GesturesDomain::loadFromStore(State& outState, QString& errorOut) const
{
    outState = State{};
    if (!m_store) {
        errorOut = QCoreApplication::translate("phosphor", "Configuration store is unavailable.");
        return false;
    }
    QJsonObject obj;
    if (!m_store->readSectionObject(QStringLiteral("gestures"), obj, errorOut)) {
        return false;
    }
    if (obj.value(QLatin1String("swipe3Horizontal")).isString()) {
        outState.swipe3Horizontal =
            normalizeSwipeAction(obj.value(QLatin1String("swipe3Horizontal")).toString(), outState.swipe3Horizontal);
    }
    if (obj.value(QLatin1String("swipe3Vertical")).isString()) {
        outState.swipe3Vertical =
            normalizeSwipeAction(obj.value(QLatin1String("swipe3Vertical")).toString(), outState.swipe3Vertical);
    }
    if (obj.value(QLatin1String("swipe4Horizontal")).isString()) {
        outState.swipe4Horizontal =
            normalizeSwipeAction(obj.value(QLatin1String("swipe4Horizontal")).toString(), outState.swipe4Horizontal);
    }
    if (obj.value(QLatin1String("swipe4Vertical")).isString()) {
        outState.swipe4Vertical =
            normalizeSwipeAction(obj.value(QLatin1String("swipe4Vertical")).toString(), outState.swipe4Vertical);
    }
    outState.bindings = obj.value(QLatin1String("bindings")).toArray();
    outState.swipeDistancePx =
        usableNumber(obj.value(QLatin1String("swipeDistancePx")), 40, 400, outState.swipeDistancePx);
    if (obj.value(QLatin1String("invertHorizontal")).isBool()) {
        outState.invertHorizontal = obj.value(QLatin1String("invertHorizontal")).toBool();
    }
    if (obj.value(QLatin1String("invertVertical")).isBool()) {
        outState.invertVertical = obj.value(QLatin1String("invertVertical")).toBool();
    }
    if (obj.value(QLatin1String("dndEdgeWorkspaceSwitch")).isBool()) {
        outState.dndEdgeWorkspaceSwitch = obj.value(QLatin1String("dndEdgeWorkspaceSwitch")).toBool();
    }
    outState.dndEdgeDelayMs =
        usableNumber(obj.value(QLatin1String("dndEdgeDelayMs")), 100, 2000, outState.dndEdgeDelayMs);
    outState.hotCornerDelayMs =
        usableNumber(obj.value(QLatin1String("hotCornerDelayMs")), 0, 2000, outState.hotCornerDelayMs);
    outState.hotCornerBarrierPx =
        usableNumber(obj.value(QLatin1String("hotCornerBarrierPx")), 0, 64, outState.hotCornerBarrierPx);

    const QJsonObject hc =
        obj.value(QLatin1String("hotCorners")).isObject() ? obj.value(QLatin1String("hotCorners")).toObject() : obj;
    if (hc.value(QLatin1String("topLeft")).isString()) {
        outState.topLeft = normalizeHotCornerAction(hc.value(QLatin1String("topLeft")).toString(), outState.topLeft);
    }
    if (hc.value(QLatin1String("topRight")).isString()) {
        outState.topRight = normalizeHotCornerAction(hc.value(QLatin1String("topRight")).toString(), outState.topRight);
    }
    if (hc.value(QLatin1String("bottomLeft")).isString()) {
        outState.bottomLeft =
            normalizeHotCornerAction(hc.value(QLatin1String("bottomLeft")).toString(), outState.bottomLeft);
    }
    if (hc.value(QLatin1String("bottomRight")).isString()) {
        outState.bottomRight =
            normalizeHotCornerAction(hc.value(QLatin1String("bottomRight")).toString(), outState.bottomRight);
    }
    const bool hasScreenEdgesObj = obj.value(QLatin1String("screenEdges")).isObject();
    const QJsonObject se = hasScreenEdgesObj ? obj.value(QLatin1String("screenEdges")).toObject() : obj;
    auto readEdge = [&](QLatin1String nestedKey, QLatin1String flatKey, QString& dst) {
        if (se.value(flatKey).isString()) {
            dst = normalizeHotCornerAction(se.value(flatKey).toString(), dst);
        }
        if (hasScreenEdgesObj && se.value(nestedKey).isString()) {
            dst = normalizeHotCornerAction(se.value(nestedKey).toString(), dst);
        }
    };
    readEdge(QLatin1String("top"), QLatin1String("edgeTop"), outState.edgeTop);
    readEdge(QLatin1String("bottom"), QLatin1String("edgeBottom"), outState.edgeBottom);
    readEdge(QLatin1String("left"), QLatin1String("edgeLeft"), outState.edgeLeft);
    readEdge(QLatin1String("right"), QLatin1String("edgeRight"), outState.edgeRight);
    return true;
}

void GesturesDomain::updateDirty()
{
    const bool nextDirty = !(m_staged == m_saved);
    if (m_dirty == nextDirty) {
        return;
    }
    m_dirty = nextDirty;
    Q_EMIT dirtyChanged();
}

} // namespace Phosphor::ControlModule
