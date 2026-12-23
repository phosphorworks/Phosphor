// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <ipc/EffectsIpcTarget.h>

#include <core/Compositor.h>
#include <gpu/AnimationPackController.h>
#include <gpu/MotionRuntime.h>
#include <gpu/PointerTrailController.h>
#include <gpu/SurfaceDecorationController.h>
#include <placement/PlacementController.h>

#include <PhosphorIpc/IpcRouter.h>

#include <QJsonArray>

#include <algorithm>

namespace Phosphor {

EffectsIpcTarget::EffectsIpcTarget(Compositor* compositor, PhosphorIpc::IpcRouter* router, QObject* parent)
    : QObject(parent)
    , m_compositor(compositor)
    , m_router(router)
{
    if (m_compositor) {
        EffectsObserver obs;
        obs.userData = this;
        obs.onOverviewChanged = &EffectsIpcTarget::handleOverviewChanged;
        obs.onTabGroupsChanged = &EffectsIpcTarget::handleTabGroupsChanged;
        m_compositor->setEffectsObserver(obs);
    }
}

EffectsIpcTarget::~EffectsIpcTarget()
{
    if (m_compositor) {
        m_compositor->setEffectsObserver(EffectsObserver{});
    }
}

void EffectsIpcTarget::setPlacementController(PlacementController* placement) noexcept
{
    m_placement = placement;
}

void EffectsIpcTarget::handleOverviewChanged(void* userData, bool active)
{
    auto* self = static_cast<EffectsIpcTarget*>(userData);
    if (!self) {
        return;
    }
    Q_EMIT self->overviewChanged(active);
    if (self->m_router) {
        self->m_router->broadcastEvent(QStringLiteral("effects"), QStringLiteral("overviewChanged"),
                                       QJsonArray{active});
    }
}

void EffectsIpcTarget::handleTabGroupsChanged(void* userData)
{
    auto* self = static_cast<EffectsIpcTarget*>(userData);
    if (!self) {
        return;
    }
    Q_EMIT self->tabGroupsChanged();
    if (self->m_router) {
        self->m_router->broadcastEvent(QStringLiteral("effects"), QStringLiteral("tabGroupsChanged"), QJsonArray{});
    }
}

QVariantMap EffectsIpcTarget::status()
{
    QVariantMap out;
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return out;
    }
    const EffectsConfig& cfg = m_compositor->effectsConfig();
    out.insert(QStringLiteral("animationsEnabled"), cfg.animationsEnabled);
    out.insert(QStringLiteral("blurEnabled"), cfg.blurEnabled);
    out.insert(QStringLiteral("blurRadiusPx"), static_cast<int>(cfg.blurRadiusPx));
    out.insert(QStringLiteral("blurStrength"), static_cast<double>(cfg.blurStrength));
    out.insert(QStringLiteral("blurNoise"), static_cast<double>(cfg.blurNoise));
    out.insert(QStringLiteral("blurBrightness"), static_cast<double>(cfg.blurBrightness));
    out.insert(QStringLiteral("blurContrast"), static_cast<double>(cfg.blurContrast));
    out.insert(QStringLiteral("blurSaturation"), static_cast<double>(cfg.blurSaturation));
    out.insert(QStringLiteral("analyticShadows"), cfg.analyticShadows);
    out.insert(QStringLiteral("wobblyEnabled"), cfg.wobblyEnabled);
    out.insert(QStringLiteral("wobblyStiffness"), static_cast<double>(cfg.wobblyStiffness));
    out.insert(QStringLiteral("wobblyDrag"), static_cast<double>(cfg.wobblyDrag));
    out.insert(QStringLiteral("layoutTransitionMs"), static_cast<int>(cfg.layoutTransitionMs));
    out.insert(QStringLiteral("workspaceSwitchMs"), static_cast<int>(cfg.workspaceSwitchMs));
    out.insert(QStringLiteral("windowAnimMs"), static_cast<int>(cfg.windowAnimMs));
    const WorkspaceStreamState& ws = m_compositor->workspaceStream();
    out.insert(QStringLiteral("overviewActive"), m_compositor->isWorkspaceOverview());
    out.insert(QStringLiteral("overviewProgress"), static_cast<double>(ws.overviewProgress));
    out.insert(QStringLiteral("overviewAnimating"), ws.overviewAnimating);
    const WorkspaceId selectedWs = (m_compositor->isWorkspaceOverview() && ws.overviewSelectedWorkspace.isValid()
                                    && m_compositor->workspaces().alive(ws.overviewSelectedWorkspace))
        ? ws.overviewSelectedWorkspace
        : m_compositor->activeWorkspace();
    if (selectedWs.isValid()) {
        if (const WorkspaceCold* const wc = m_compositor->workspaces().cold(selectedWs)) {
            out.insert(QStringLiteral("selectedWorkspace"), QString::fromStdString(wc->uuid));
        }
        if (const WorkspaceHot* const wh = m_compositor->workspaces().hot(selectedWs)) {
            out.insert(QStringLiteral("selectedWorkspaceNumber"), static_cast<int>(wh->number));
        }
    }
    out.insert(QStringLiteral("activeEffects"), m_compositor->hasActiveEffects());
    out.insert(QStringLiteral("reducedMotion"), m_compositor->isReducedMotion());
    out.insert(QStringLiteral("tabGroupCount"), static_cast<int>(m_compositor->tabGroups().size()));

    bool anyPointerTrailActive = false;
    for (const OutputId oid : m_compositor->outputs().ids()) {
        if (m_compositor->hasActivePointerTrail(oid)) {
            anyPointerTrailActive = true;
            break;
        }
    }
    out.insert(QStringLiteral("activePointerTrail"), anyPointerTrailActive);

    if (m_placement) {
        out.insert(QStringLiteral("ruleCount"), m_placement->loadedRuleCount());
        if (const auto* motion = m_placement->motionRuntime()) {
            out.insert(QStringLiteral("curveCount"), static_cast<int>(motion->curveRegistry().knownTypes().size()));
        }
        if (const auto* anim = m_placement->animationPackController()) {
            out.insert(QStringLiteral("animationPackCount"), static_cast<int>(anim->availablePackIds().size()));
        }
        if (const auto* surf = m_placement->surfaceDecorationController()) {
            out.insert(QStringLiteral("surfacePackCount"), static_cast<int>(surf->availablePackIds().size()));
            out.insert(QStringLiteral("pausedSurfaceViews"), static_cast<int>(surf->pausedTimeViewCount()));
        }
        if (const auto* ptr = m_placement->pointerTrailController()) {
            out.insert(QStringLiteral("pointerPackCount"), static_cast<int>(ptr->availablePackIds().size()));
        }
    }
    return out;
}

QVariantMap EffectsIpcTarget::packs()
{
    QVariantMap out;
    if (!m_placement) {
        out.insert(QStringLiteral("animation"), QStringList{});
        out.insert(QStringLiteral("surface"), QStringList{});
        out.insert(QStringLiteral("pointer"), QStringList{});
        out.insert(QStringLiteral("curves"), QStringList{});
        return out;
    }
    out.insert(QStringLiteral("animation"),
               m_placement->animationPackController() ? m_placement->animationPackController()->availablePackIds()
                                                      : QStringList{});
    out.insert(QStringLiteral("surface"),
               m_placement->surfaceDecorationController()
                   ? m_placement->surfaceDecorationController()->availablePackIds()
                   : QStringList{});
    out.insert(QStringLiteral("pointer"),
               m_placement->pointerTrailController() ? m_placement->pointerTrailController()->availablePackIds()
                                                     : QStringList{});
    out.insert(QStringLiteral("curves"),
               m_placement->motionRuntime() ? m_placement->motionRuntime()->curveRegistry().knownTypes()
                                            : QStringList{});
    return out;
}

QVariantMap EffectsIpcTarget::windowEffects(const QString& stableId)
{
    QVariantMap out;
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return out;
    }
    ViewId vid;
    if (m_placement) {
        vid = m_placement->resolveViewByWindowId(stableId);
    } else {
        const QByteArray utf8 = stableId.toUtf8();
        vid =
            m_compositor->viewIdFromStableId(std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())));
    }
    const ViewHot* const vh = vid.isValid() ? m_compositor->views().hot(vid) : nullptr;
    if (!vh) {
        sendErrorReply(QStringLiteral("Unknown window id"));
        return out;
    }
    out.insert(QStringLiteral("opacity"), static_cast<double>(vh->opacity));
    out.insert(QStringLiteral("scrollFactor"), static_cast<double>(vh->scrollFactor));
    out.insert(QStringLiteral("keepPlacement"), vh->keepPlacement);
    out.insert(QStringLiteral("animationsExcluded"), vh->animationsExcluded);
    out.insert(QStringLiteral("decorationsExcluded"), vh->decorationsExcluded);
    out.insert(QStringLiteral("keepAbove"), vh->keepAbove);
    out.insert(QStringLiteral("keepBelow"), vh->keepBelow);
    out.insert(QStringLiteral("noBorder"), vh->noBorder);
    out.insert(QStringLiteral("ruleShielded"), m_compositor->isRuleShieldedView(vid));
    if (m_placement && m_placement->surfaceDecorationController()) {
        const auto* surf = m_placement->surfaceDecorationController();
        out.insert(QStringLiteral("surfacePath"), surf->surfacePathForView(*m_compositor, vid));
        out.insert(QStringLiteral("viewTimePaused"), surf->isViewTimePaused(vid));
    }
    return out;
}

bool EffectsIpcTarget::reloadRules()
{
    if (!m_placement) {
        sendErrorReply(QStringLiteral("Placement controller is unavailable"));
        return false;
    }
    m_placement->reloadWindowRules();
    m_placement->syncFacetSettingsToEffects();
    return true;
}

bool EffectsIpcTarget::setOverview(bool active)
{
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return false;
    }
    m_compositor->setWorkspaceOverview(active);
    return true;
}

bool EffectsIpcTarget::toggleOverview()
{
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return false;
    }
    m_compositor->setWorkspaceOverview(!m_compositor->isWorkspaceOverview());
    return m_compositor->isWorkspaceOverview();
}

QVariantMap EffectsIpcTarget::overviewState()
{
    QVariantMap out;
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return out;
    }
    const WorkspaceStreamState& ws = m_compositor->workspaceStream();
    const bool active = m_compositor->isWorkspaceOverview();
    out.insert(QStringLiteral("active"), active);
    out.insert(QStringLiteral("overviewActive"), active);
    out.insert(QStringLiteral("progress"), static_cast<double>(ws.overviewProgress));
    out.insert(QStringLiteral("overviewProgress"), static_cast<double>(ws.overviewProgress));
    out.insert(QStringLiteral("animating"), ws.overviewAnimating);

    const WorkspaceId selectedWs = (active && ws.overviewSelectedWorkspace.isValid()
                                    && m_compositor->workspaces().alive(ws.overviewSelectedWorkspace))
        ? ws.overviewSelectedWorkspace
        : m_compositor->activeWorkspace();
    QString selectedUuid;
    QString selectedName;
    int selectedNumber = 0;
    if (selectedWs.isValid()) {
        if (const WorkspaceCold* const wc = m_compositor->workspaces().cold(selectedWs)) {
            selectedUuid = QString::fromStdString(wc->uuid);
            selectedName = QString::fromStdString(wc->name);
        }
        if (const WorkspaceHot* const wh = m_compositor->workspaces().hot(selectedWs)) {
            selectedNumber = static_cast<int>(wh->number);
        }
    }
    out.insert(QStringLiteral("selectedWorkspace"), selectedUuid);
    out.insert(QStringLiteral("selectedWorkspaceName"), selectedName);
    out.insert(QStringLiteral("selectedWorkspaceNumber"), selectedNumber);

    QString hoveredUuid;
    if (ws.overviewHoveredWorkspace.isValid()) {
        if (const WorkspaceCold* const hwc = m_compositor->workspaces().cold(ws.overviewHoveredWorkspace)) {
            hoveredUuid = QString::fromStdString(hwc->uuid);
        }
    }
    out.insert(QStringLiteral("hoveredWorkspace"), hoveredUuid);

    QString hoveredWinId;
    if (ws.overviewHoveredView.isValid()) {
        if (const ViewCold* const hvc = m_compositor->views().cold(ws.overviewHoveredView)) {
            hoveredWinId = QString::fromStdString(hvc->stableId);
        }
    }
    out.insert(QStringLiteral("hoveredWindowId"), hoveredWinId);
    return out;
}

bool EffectsIpcTarget::setWobbly(bool enabled)
{
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return false;
    }
    EffectsConfig cfg = m_compositor->effectsConfig();
    cfg.wobblyEnabled = enabled;
    m_compositor->setEffectsConfig(cfg);
    return true;
}

bool EffectsIpcTarget::setAnimations(bool enabled)
{
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return false;
    }
    if (enabled && m_compositor->animationsForcedOff()) {
        sendErrorReply(
            QStringLiteral("Test mode keeps animations off. Start Phosphor with --animations to allow them"));
        return false;
    }
    // The placement settings own the switch, so a change made here also shows on the settings page.
    if (m_placement && m_placement->setAnimationsEnabled(enabled)) {
        return true;
    }
    EffectsConfig cfg = m_compositor->effectsConfig();
    cfg.animationsEnabled = enabled;
    m_compositor->setEffectsConfig(cfg);
    return true;
}

bool EffectsIpcTarget::setBlur(bool enabled, int radiusPx, double strength)
{
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return false;
    }
    EffectsConfig cfg = m_compositor->effectsConfig();
    cfg.blurEnabled = enabled;
    if (radiusPx >= 0) {
        cfg.blurRadiusPx = static_cast<std::uint16_t>(std::clamp(radiusPx, 0, 64));
    }
    if (strength >= 0.0) {
        cfg.blurStrength = static_cast<float>(std::clamp(strength, 0.0, 1.0));
    }
    m_compositor->setEffectsConfig(cfg);
    return true;
}

bool EffectsIpcTarget::shadeWindow(const QString& stableId, bool shaded)
{
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return false;
    }
    const QByteArray utf8 = stableId.toUtf8();
    const ViewId vid =
        m_compositor->viewIdFromStableId(std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())));
    if (!vid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown window id"));
        return false;
    }
    if (!m_compositor->setViewShaded(vid, shaded)) {
        sendErrorReply(QStringLiteral("Window cannot be shaded in its current state"));
        return false;
    }
    return true;
}

QString EffectsIpcTarget::groupWindows(const QString& firstStableId, const QString& secondStableId)
{
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return {};
    }
    const QByteArray u1 = firstStableId.toUtf8();
    const QByteArray u2 = secondStableId.toUtf8();
    const ViewId v1 =
        m_compositor->viewIdFromStableId(std::string_view(u1.constData(), static_cast<std::size_t>(u1.size())));
    const ViewId v2 =
        m_compositor->viewIdFromStableId(std::string_view(u2.constData(), static_cast<std::size_t>(u2.size())));
    const ViewHot* const vh1 = v1.isValid() ? m_compositor->views().hot(v1) : nullptr;
    const ViewHot* const vh2 = v2.isValid() ? m_compositor->views().hot(v2) : nullptr;
    if (!vh1 || !vh1->mapped || !vh2 || !vh2->mapped || v1 == v2) {
        sendErrorReply(QStringLiteral("Grouping requires two distinct mapped window ids"));
        return {};
    }
    const TabGroupId gid = m_compositor->createTabGroup(v1);
    if (!gid.isValid() || !m_compositor->addViewToTabGroup(gid, v2)) {
        sendErrorReply(QStringLiteral("Failed to add window to tab group"));
        return {};
    }
    return QStringLiteral("tab-group-%1").arg(gid.index());
}

bool EffectsIpcTarget::ungroupWindow(const QString& stableId)
{
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return false;
    }
    const QByteArray utf8 = stableId.toUtf8();
    const ViewId vid =
        m_compositor->viewIdFromStableId(std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())));
    if (!vid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown window id"));
        return false;
    }
    return m_compositor->removeViewFromTabGroup(vid);
}

bool EffectsIpcTarget::activateTab(const QString& stableId)
{
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return false;
    }
    const QByteArray utf8 = stableId.toUtf8();
    const ViewId vid =
        m_compositor->viewIdFromStableId(std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())));
    const ViewHot* const vh = vid.isValid() ? m_compositor->views().hot(vid) : nullptr;
    if (!vh || !vh->tabGroup.isValid()) {
        sendErrorReply(QStringLiteral("Window is not in a tab group"));
        return false;
    }
    return m_compositor->activateTabInGroup(vh->tabGroup, vid);
}

QVariantList EffectsIpcTarget::listTabGroups()
{
    QVariantList groups;
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return groups;
    }
    for (const TabGroupId gid : m_compositor->tabGroups().ids()) {
        const TabGroupHot* const gh = m_compositor->tabGroups().hot(gid);
        const TabGroupCold* const gc = m_compositor->tabGroups().cold(gid);
        if (!gh || !gc) {
            continue;
        }
        QVariantMap item;
        item.insert(QStringLiteral("id"), QStringLiteral("tab-group-%1").arg(gid.index()));
        if (const ViewCold* const avc = m_compositor->views().cold(gh->activeView)) {
            item.insert(QStringLiteral("activeWindowId"), QString::fromStdString(avc->stableId));
        }
        QStringList members;
        for (const ViewId vid : gc->views) {
            if (const ViewCold* const vc = m_compositor->views().cold(vid)) {
                members.append(QString::fromStdString(vc->stableId));
            }
        }
        item.insert(QStringLiteral("windows"), members);
        groups.append(item);
    }
    return groups;
}

} // namespace Phosphor
