// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <placement/InProcessOverlayHost.h>
#include <placement/OverviewView.h>
#include <placement/PlacementController.h>
#include <placement/CompositorWorkspaceHost.h>
#include <placement/ShellCheatsheet.h>
#include <placement/ShellMessage.h>
#include <placement/SwitcherView.h>

#include <input/PhosphorShortcutBackend.h>

#include <PhosphorAnimation/PhosphorCurve.h>
#include <PhosphorCompositor/DecorationDefaults.h>
#include <PhosphorCompositor/RunningWindowsDecisions.h>
#include <PhosphorContext/ContextResolver.h>
#include <PhosphorEngineRules/ActionParams.h>
#include <PhosphorEngineRules/ActionSlots.h>
#include <PhosphorEngineRules/ActionTypes.h>
#include <PhosphorEngineRules/ExclusionRules.h>
#include <PhosphorEngineRules/MatchFields.h>
#include <PhosphorEngineRules/Registration.h>
#include <PhosphorEngineRuntime/DesktopRuleRemap.h>
#include <PhosphorEngineRuntime/AutotileService.h>
#include <PhosphorEngineRuntime/ConfigDefaults.h>
#include <PhosphorEngineRuntime/ControlService.h>
#include <PhosphorEngineRuntime/DecorationSurfaces.h>
#include <PhosphorEngineRuntime/DragResolver.h>
#include <PhosphorEngine/GeometryUtils.h>
#include <PhosphorEngineRuntime/GeometryUtils.h>
#include <PhosphorEngineRuntime/IIdleSource.h>
#include <PhosphorEngineRuntime/LayoutService.h>
#include <PhosphorEngineRuntime/OverlayControlService.h>
#include <PhosphorEngineRuntime/OverlayService.h>
#include <PhosphorEngineRuntime/RuleService.h>
#include <PhosphorEngineRuntime/ScreenModeRouter.h>
#include <PhosphorEngineRuntime/ScrollingService.h>
#include <PhosphorEngineRuntime/Settings.h>
#include <PhosphorEngineRuntime/SettingsService.h>
#include <PhosphorEngineRuntime/ShaderService.h>
#include <PhosphorEngineRuntime/SnapService.h>
#include <PhosphorEngineRuntime/ShortcutManager.h>
#include <PhosphorEngineRuntime/ShortcutManagerIds.h>
#include <PhosphorEngineRuntime/TilingService.h>
#include <PhosphorEngineRuntime/WindowTracker.h>
#include <PhosphorFsLoader/FileLock.h>
#include <PhosphorIdentity/VirtualScreenId.h>
#include <PhosphorIdentity/WindowId.h>
#include <PhosphorIpc/IpcRouter.h>
#include <PhosphorLayer/ILayerShellTransport.h>
#include <PhosphorPaths/SuiteDirectories.h>
#include <PhosphorEngine/PlacementModeDescriptor.h>
#include <PhosphorEngine/PlacementModeRegistry.h>
#include <PhosphorEngine/ScrollEngineBase.h>
#include <PhosphorLayoutApi/ModeId.h>
#include <PhosphorProtocol/AutotileTypes.h>
#include <PhosphorProtocol/DragTypes.h>
#include <PhosphorProtocol/ServiceConstants.h>
#include <PhosphorProtocol/WindowTypes.h>
#include <PhosphorRules/FieldRegistry.h>
#include <PhosphorRules/RuleAction.h>
#include <PhosphorScreens/IPanelSource.h>
#include <PhosphorScreens/IPhysicalScreenSource.h>
#include <PhosphorScreens/Manager.h>
#include <PhosphorScreens/ScreenIdentity.h>
#include <PhosphorSnapEngine/SnapEngine.h>
#include <PhosphorSnapEngine/SnapState.h>
#include <PhosphorSurface/SurfacePackLocation.h>
#include <PhosphorWorkspaces/IVirtualDesktopBackend.h>
#include <PhosphorZoneRendering/OverlayPackLocation.h>
#include <PhosphorZones/AssignmentEntry.h>
#include <PhosphorZones/Layout.h>
#include <PhosphorZones/LayoutRegistry.h>
#include <PhosphorZones/LayoutUtils.h>
#include <PhosphorZones/ScrollingTemplate.h>
#include <PhosphorZones/Zone.h>

#include "xdg-shell-server-protocol.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLoggingCategory>
#include <QMetaObject>
#include <QPointer>
#include <QProcessEnvironment>
#include <QRect>
#include <QScopedValueRollback>
#include <QScreen>
#include <QSet>
#include <QStandardPaths>
#include <QString>
#include <QTimer>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <limits>
#include <linux/input-event-codes.h>
#include <mutex>
#include <ranges>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

namespace Phosphor {

namespace {

Q_LOGGING_CATEGORY(lcPhosphorPlacement, "phosphor.placement")

/// The shortcuts of the engine that nothing handles here. The compositor owns the workspaces and their keys.
QSet<QString> unhandledShortcuts()
{
    using namespace PhosphorEngineRuntime::ShortcutIds;
    QSet<QString> ids;
    for (const char* const id :
         {kIdWorkspaceFocusUp, kIdWorkspaceFocusDown, kIdWorkspaceMoveWindowUp, kIdWorkspaceMoveWindowDown,
          kIdWorkspaceMoveColumnUp, kIdWorkspaceMoveColumnDown, kIdWorkspaceReorderUp, kIdWorkspaceReorderDown,
          kIdWorkspaceMoveToMonitorLeft, kIdWorkspaceMoveToMonitorRight}) {
        ids.insert(QString::fromLatin1(id));
    }
    return ids;
}

/// The settings of the engine that nothing applies here. The compositor draws the borders, the title bars, and the
/// opacity of windows from its own configuration. It owns the workspaces and animates each window.
QStringList unappliedSettings()
{
    QStringList names{
        QStringLiteral("showWindowBorder"),
        QStringLiteral("windowBorderScope"),
        QStringLiteral("windowBorderWidth"),
        QStringLiteral("windowBorderRadius"),
        QStringLiteral("windowBorderColorActive"),
        QStringLiteral("windowBorderColorActiveRaw"),
        QStringLiteral("windowBorderColorInactive"),
        QStringLiteral("windowBorderColorInactiveRaw"),
        QStringLiteral("hideWindowTitleBars"),
        QStringLiteral("windowTitleBarScope"),
        QStringLiteral("showWindowOpacityTint"),
        QStringLiteral("windowOpacityTintScope"),
        QStringLiteral("windowOpacity"),
        QStringLiteral("windowTintStrength"),
        QStringLiteral("windowTintColor"),
        QStringLiteral("windowTintColorRaw"),
        QStringLiteral("focusFadeDuration"),
        QStringLiteral("decorationExcludeTransientWindows"),
        QStringLiteral("decorationMinimumWindowWidth"),
        QStringLiteral("decorationMinimumWindowHeight"),
        QStringLiteral("animationExcludeTransientWindows"),
        QStringLiteral("animationExcludeNotificationsAndOsd"),
        QStringLiteral("animationMinimumWindowWidth"),
        QStringLiteral("animationMinimumWindowHeight"),
    };
    for (const QLatin1String verb :
         {QLatin1String("FocusUp"), QLatin1String("FocusDown"), QLatin1String("MoveWindowUp"),
          QLatin1String("MoveWindowDown"), QLatin1String("MoveColumnUp"), QLatin1String("MoveColumnDown"),
          QLatin1String("ReorderUp"), QLatin1String("ReorderDown"), QLatin1String("MoveToMonitorLeft"),
          QLatin1String("MoveToMonitorRight")}) {
        names.append(QLatin1String("workspace") + verb + QLatin1String("Shortcut"));
    }
    for (int slot = 1; slot <= 9; ++slot) {
        names.append(QStringLiteral("workspaceFocusSlot%1Shortcut").arg(slot));
        names.append(QStringLiteral("workspaceMoveSlot%1Shortcut").arg(slot));
    }
    return names;
}

static_assert(static_cast<double>(Compositor::kMinViewScrollFactor)
              == static_cast<double>(static_cast<float>(PhosphorEngineRules::MinScrollFactor)));
static_assert(static_cast<double>(Compositor::kMaxViewScrollFactor)
              == static_cast<double>(static_cast<float>(PhosphorEngineRules::MaxScrollFactor)));
static_assert(PhosphorCompositor::DecorationDefaults::BlurScaleMultiplierMin == 0.25);
static_assert(PhosphorCompositor::DecorationDefaults::BlurScaleMultiplierMax == 2.0);

[[nodiscard]] QStringList discoverDataSubdirs(const QString& relativeSubdir, const QStringList& extraPaths,
                                              bool includeSystemLocations)
{
    QStringList dirs;
    if (includeSystemLocations) {
        const QStringList dataLocations = QStandardPaths::standardLocations(QStandardPaths::GenericDataLocation);
        for (const QString& base : dataLocations) {
            const QString candidate = QDir(base).filePath(relativeSubdir);
            if (QDir(candidate).exists() && !dirs.contains(candidate)) {
                dirs.append(candidate);
            }
        }
        // WatchedDirectorySet::addSearchPaths defaults to LowestPriorityFirst:
        // reverse so user data dirs override system dirs, then append explicit extras.
        std::reverse(dirs.begin(), dirs.end());
    }
    for (const QString& extra : extraPaths) {
        if (!extra.isEmpty() && QDir(extra).exists() && !dirs.contains(extra)) {
            dirs.append(extra);
        }
    }
    return dirs;
}

[[nodiscard]] QString utf8ToQString(std::string_view sv)
{
    return QString::fromUtf8(sv.data(), static_cast<qsizetype>(sv.size()));
}

[[nodiscard]] QScreen* findQScreenByName(const QString& name)
{
    if (name.isEmpty()) {
        return nullptr;
    }
    for (QScreen* screen : QGuiApplication::screens()) {
        if (screen && screen->name() == name) {
            return screen;
        }
    }
    return nullptr;
}

[[nodiscard]] PhosphorScreens::PhysicalScreen makePhysicalScreen(const OutputHot& hot, const OutputCold& cold)
{
    PhosphorScreens::PhysicalScreen s;
    s.name = utf8ToQString(cold.name);
    s.geometry =
        QRect(hot.logicalGeometry.x, hot.logicalGeometry.y, hot.logicalGeometry.width, hot.logicalGeometry.height);
    s.qscreen = findQScreenByName(s.name);
    s.identifier = s.qscreen ? PhosphorScreens::ScreenIdentity::identifierFor(s.qscreen) : s.name;
    return s;
}

/// The facts of the session and of the screen that @p query does not have.
[[nodiscard]] QSet<PhosphorRules::Field> unknownFacts(const PhosphorRules::WindowQuery& query)
{
    using PhosphorRules::Field;
    QSet<Field> unknown;
    const auto note = [&unknown](bool isKnown, Field field) {
        if (!isKnown) {
            unknown.insert(field);
        }
    };
    note(!query.colorScheme.isEmpty(), Field::ColorScheme);
    note(!query.screenOrientation.isEmpty(), Field::ScreenOrientation);
    note(!query.screenAspectRatio.isEmpty(), Field::ScreenAspectRatio);
    note(query.screenWidth.has_value(), Field::ScreenWidth);
    note(query.screenHeight.has_value(), Field::ScreenHeight);
    return unknown;
}

/// Asks the rules of @p evaluator. A rule "not in dark mode" does not apply while the color scheme is unknown.
[[nodiscard]] PhosphorRules::ResolvedActions resolveByKnownFacts(const PhosphorRules::RuleEvaluator& evaluator,
                                                                 const PhosphorRules::WindowQuery& query)
{
    const QSet<PhosphorRules::Field> unknown = unknownFacts(query);
    if (unknown.isEmpty()) {
        return evaluator.resolve(query);
    }
    return evaluator.resolveFiltered(query, [&unknown](const PhosphorRules::Rule& rule) {
        return !rule.match.negatesAnyField(unknown);
    });
}

void ensurePlacementHostInitialized()
{
    static std::once_flag once;
    std::call_once(once, []() {
        PhosphorSurfaceShaders::setSurfacePackDataSubdir(
            PhosphorPaths::commonDataSubdir(QStringLiteral("shaders/surface")));
        PhosphorZoneRendering::setOverlayPackDataSubdir(PhosphorEngineRuntime::ConfigDefaults::overlaysSubdir());
        PhosphorEngineRuntime::registerDecorationSurfaces();
        PhosphorEngineRules::registerAllActions(PhosphorRules::ActionRegistry::instance());
        PhosphorEngineRules::registerPlacementFields(PhosphorRules::FieldRegistry::instance());
    });
}

/// Fallback transport used only when PlacementController runs without a GPU
/// device or renderer (for example pure placement logic tests).
class DisabledLayerShellTransport final : public PhosphorLayer::ILayerShellTransport
{
public:
    bool isSupported() const override
    {
        return false;
    }

    std::unique_ptr<PhosphorLayer::ITransportHandle> attach(QQuickWindow* /*win*/,
                                                            const PhosphorLayer::TransportAttachArgs& /*args*/) override
    {
        return nullptr;
    }

    CompositorLostCookie addCompositorLostCallback(CompositorLostCallback /*cb*/) override
    {
        return 1;
    }

    void removeCompositorLostCallback(CompositorLostCookie /*cookie*/) override
    {
    }
};

[[nodiscard]] OutputId outputAtCursor(const Compositor& comp) noexcept
{
    const auto px = static_cast<std::int32_t>(std::floor(comp.input().pointerX()));
    const auto py = static_cast<std::int32_t>(std::floor(comp.input().pointerY()));
    OutputId firstEnabled;
    for (const OutputId oid : comp.outputs().ids()) {
        const OutputHot* const oh = comp.outputs().hot(oid);
        if (!oh || !oh->enabled) {
            continue;
        }
        if (!firstEnabled.isValid()) {
            firstEnabled = oid;
        }
        const RectI g = oh->logicalGeometry;
        if (px >= g.x && px < g.x + g.width && py >= g.y && py < g.y + g.height) {
            return oid;
        }
    }
    if (const ViewId active = comp.activeView(); active.isValid()) {
        if (const ViewHot* const vh = comp.views().hot(active); vh && vh->output.isValid()) {
            return vh->output;
        }
    }
    return firstEnabled;
}

} // namespace

QStringList defaultPlacementHostCapabilities()
{
    return {
        QStringLiteral("zones"),       QStringLiteral("tiling"),   QStringLiteral("scrolling"),
        QStringLiteral("drag-insert"), QStringLiteral("overview"),
    };
}

QString resolvePlacementPluginDir(const QString& applicationDir, const QString& relativeInstalledDir,
                                  const QString& fallbackInstalledDir)
{
    const QString appDir = applicationDir.isEmpty()
        ? (QCoreApplication::instance() ? QCoreApplication::applicationDirPath() : QString())
        : applicationDir;
    const QString relInstalled = relativeInstalledDir.isEmpty()
#ifdef PHOSPHOR_PLACEMENT_PLUGIN_REL_DIR
        ? QStringLiteral(PHOSPHOR_PLACEMENT_PLUGIN_REL_DIR)
#else
        ? QString()
#endif
        : relativeInstalledDir;
    const QString fallback = fallbackInstalledDir.isEmpty()
#ifdef PHOSPHOR_PLACEMENT_PLUGIN_DIR
        ? QStringLiteral(PHOSPHOR_PLACEMENT_PLUGIN_DIR)
#else
        ? QString()
#endif
        : fallbackInstalledDir;

    if (!appDir.isEmpty()) {
        const QDir base(QFileInfo(appDir).absoluteFilePath());
        const QStringList candidates = {
            relInstalled.isEmpty() ? QString() : QDir::cleanPath(base.filePath(relInstalled)),
            QDir::cleanPath(base.filePath(QStringLiteral("../plugins/placement-engine"))),
            QDir::cleanPath(base.filePath(QStringLiteral("plugins/placement-engine"))),
        };
        for (const QString& candidate : candidates) {
            if (!candidate.isEmpty() && QDir(candidate).exists()) {
                return candidate;
            }
        }
    }
    return fallback;
}

/// Native IPhysicalScreenSource fed directly by Phosphor::Compositor outputs.
class PhosphorPhysicalScreenSource final : public PhosphorScreens::IPhysicalScreenSource
{
    Q_OBJECT

public:
    explicit PhosphorPhysicalScreenSource(Compositor* compositor, QObject* parent = nullptr)
        : PhosphorScreens::IPhysicalScreenSource(parent)
        , m_compositor(compositor)
    {
        refreshFromCompositor();
    }

    QVector<PhosphorScreens::PhysicalScreen> screens() const override
    {
        return m_screens;
    }

    PhosphorScreens::PhysicalScreen primaryScreen() const override
    {
        return m_screens.isEmpty() ? PhosphorScreens::PhysicalScreen{} : m_screens.first();
    }

    [[nodiscard]] QString identifierForOutput(OutputId id) const
    {
        const auto it = m_byOutputId.constFind(id.raw);
        return it != m_byOutputId.constEnd() ? it.value().identifier : QString();
    }

    void refreshIdentifiers()
    {
        PhosphorScreens::ScreenIdentity::invalidateComputedIdentifiers();
        for (PhosphorScreens::PhysicalScreen& s : m_screens) {
            s.qscreen = findQScreenByName(s.name);
            s.identifier = s.qscreen ? PhosphorScreens::ScreenIdentity::identifierFor(s.qscreen) : s.name;
        }
        for (auto it = m_byOutputId.begin(); it != m_byOutputId.end(); ++it) {
            it.value().qscreen = findQScreenByName(it.value().name);
            it.value().identifier = it.value().qscreen
                ? PhosphorScreens::ScreenIdentity::identifierFor(it.value().qscreen)
                : it.value().name;
        }
    }

    void refreshFromCompositor()
    {
        PhosphorScreens::ScreenIdentity::invalidateComputedIdentifiers();
        m_screens.clear();
        m_byOutputId.clear();
        if (!m_compositor) {
            return;
        }
        for (const OutputId oid : m_compositor->outputs().ids()) {
            const OutputHot* const oh = m_compositor->outputs().hot(oid);
            const OutputCold* const oc = m_compositor->outputs().cold(oid);
            if (!oh || !oc || !oh->enabled) {
                continue;
            }
            const auto screen = makePhysicalScreen(*oh, *oc);
            m_screens.push_back(screen);
            m_byOutputId.insert(oid.raw, screen);
        }
    }

    void onOutputAdded(OutputId id, const OutputHot& hot, const OutputCold& cold)
    {
        refreshIdentifiers();
        const auto screen = makePhysicalScreen(hot, cold);
        m_byOutputId.insert(id.raw, screen);
        const auto it = std::find_if(m_screens.begin(), m_screens.end(), [&screen](const auto& existing) {
            return existing.name == screen.name;
        });
        if (it != m_screens.end()) {
            *it = screen;
            Q_EMIT screenGeometryChanged(screen);
        } else {
            m_screens.push_back(screen);
            Q_EMIT screenAdded(screen);
        }
    }

    void onOutputUpdated(OutputId id, const OutputHot& hot, const OutputCold& cold)
    {
        if (!hot.enabled) {
            onOutputRemoved(id);
            return;
        }
        const auto screen = makePhysicalScreen(hot, cold);
        m_byOutputId.insert(id.raw, screen);
        const auto it = std::find_if(m_screens.begin(), m_screens.end(), [&screen](const auto& existing) {
            return existing.name == screen.name;
        });
        if (it != m_screens.end()) {
            *it = screen;
            Q_EMIT screenGeometryChanged(screen);
        } else {
            m_screens.push_back(screen);
            Q_EMIT screenAdded(screen);
        }
    }

    void onOutputRemoved(OutputId id)
    {
        const auto mapIt = m_byOutputId.find(id.raw);
        if (mapIt == m_byOutputId.end()) {
            return;
        }
        PhosphorScreens::PhysicalScreen removed = mapIt.value();
        m_byOutputId.erase(mapIt);
        const QString removedName = removed.name;
        m_screens.erase(std::remove_if(m_screens.begin(), m_screens.end(),
                                       [&removedName](const PhosphorScreens::PhysicalScreen& s) {
                                           return s.name == removedName;
                                       }),
                        m_screens.end());
        // QPA's syncOutputRemoved can destroy the QScreen before PlacementObserver::onOutputRemoved runs;
        // never emit a dangling QScreen* in PhysicalScreen::qscreen.
        if (removed.qscreen && !QGuiApplication::screens().contains(removed.qscreen)) {
            removed.qscreen = nullptr;
        }
        PhosphorScreens::ScreenIdentity::invalidateEdidCache(removedName);
        refreshIdentifiers();
        Q_EMIT screenRemoved(removed);
    }

private:
    Compositor* m_compositor = nullptr;
    QVector<PhosphorScreens::PhysicalScreen> m_screens;
    QHash<std::uint64_t, PhosphorScreens::PhysicalScreen> m_byOutputId;
};

/// Native IPanelSource fed directly by Phosphor::Compositor's wlr-layer-shell exclusive zones.
class PhosphorPanelSource final : public PhosphorScreens::IPanelSource
{
    Q_OBJECT

public:
    explicit PhosphorPanelSource(Compositor* compositor, QObject* parent = nullptr)
        : PhosphorScreens::IPanelSource(parent)
        , m_compositor(compositor)
    {
    }

    void start() override
    {
        m_running = true;
        m_ready = true;
        // Announce initial panel geometry readiness synchronously (matching NoOpPanelSource)
        // so ScreenManager emits panelGeometryReady() immediately on startup.
        Q_EMIT panelOffsetsChanged(nullptr);
    }

    void stop() override
    {
        m_running = false;
    }

    Offsets currentOffsets(QScreen* screen) const override
    {
        if (!m_compositor || !screen) {
            return {};
        }
        const QByteArray utf8 = screen->name().toUtf8();
        const OutputId oid =
            m_compositor->outputByName(std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())));
        const OutputHot* const oh = m_compositor->outputs().hot(oid);
        if (!oh) {
            return {};
        }
        return Offsets{oh->exclusiveInsets.top, oh->exclusiveInsets.bottom, oh->exclusiveInsets.left,
                       oh->exclusiveInsets.right};
    }

    bool ready() const override
    {
        return m_ready;
    }

    void requestRequery(int delayMs = 0) override
    {
        if (delayMs <= 0) {
            Q_EMIT requeryCompleted();
            return;
        }
        QTimer::singleShot(delayMs, this, [this]() {
            Q_EMIT requeryCompleted();
        });
    }

    void notifyOutputOffsetsChanged(const QString& outputName)
    {
        if (!m_running) {
            return;
        }
        for (QScreen* screen : QGuiApplication::screens()) {
            if (screen && screen->name() == outputName) {
                Q_EMIT panelOffsetsChanged(screen);
                return;
            }
        }
    }

private:
    Compositor* m_compositor = nullptr;
    bool m_running = false;
    bool m_ready = false;
};

/// Native IIdleSource backed directly by Phosphor::Compositor's ext-idle-notify-v1 tracker.
class PhosphorIdleSource final : public PhosphorEngineRuntime::IIdleSource
{
    Q_OBJECT

public:
    explicit PhosphorIdleSource(Compositor* compositor, QObject* parent = nullptr)
        : PhosphorEngineRuntime::IIdleSource(parent)
        , m_compositor(compositor)
    {
    }

    ~PhosphorIdleSource() override
    {
        disarm(/*emitSignals=*/false);
    }

    void setIdleTimeout(int timeoutMs) override
    {
        if (!m_compositor || timeoutMs <= 0) {
            disarm(/*emitSignals=*/true);
            return;
        }
        constexpr int kMaxTimeoutMs = 86400 * 1000;
        const std::uint32_t clampedMs = static_cast<std::uint32_t>(std::min<int>(timeoutMs, kMaxTimeoutMs));
        if (m_armed && m_watcherId != 0 && m_timeoutMs == clampedMs) {
            return;
        }
        m_armed = true;
        m_timeoutMs = clampedMs;
        if (m_watcherId == 0) {
            m_watcherId =
                m_compositor->idle().addInternalWatcher(clampedMs, /*respectInhibitors=*/true, this,
                                                        &PhosphorIdleSource::cbIdled, &PhosphorIdleSource::cbResumed);
        } else {
            m_compositor->idle().updateInternalWatcherTimeout(m_watcherId, clampedMs);
        }
    }

    bool isArmed() const override
    {
        return m_armed;
    }

    bool isIdle() const override
    {
        return m_idle;
    }

private:
    void disarm(bool emitSignals)
    {
        const bool wasIdle = m_idle;
        m_armed = false;
        m_idle = false;
        m_timeoutMs = 0;
        if (m_compositor && m_watcherId != 0) {
            m_compositor->idle().removeInternalWatcher(m_watcherId);
            m_watcherId = 0;
        }
        if (emitSignals && wasIdle) {
            Q_EMIT resumed();
        }
    }

    static void cbIdled(void* userData)
    {
        auto* self = static_cast<PhosphorIdleSource*>(userData);
        if (self && !self->m_idle) {
            self->m_idle = true;
            Q_EMIT self->idled();
        }
    }

    static void cbResumed(void* userData)
    {
        auto* self = static_cast<PhosphorIdleSource*>(userData);
        if (self && self->m_idle) {
            self->m_idle = false;
            Q_EMIT self->resumed();
        }
    }

    Compositor* m_compositor = nullptr;
    std::uint64_t m_watcherId = 0;
    std::uint32_t m_timeoutMs = 0;
    bool m_armed = false;
    bool m_idle = false;
};

/// Native IVirtualDesktopBackend fed directly by Phosphor::Compositor workspaces.
class PhosphorVirtualDesktopBackend final : public PhosphorWorkspaces::IVirtualDesktopBackend
{
    Q_OBJECT

public:
    explicit PhosphorVirtualDesktopBackend(Compositor* compositor, QObject* parent = nullptr)
        : PhosphorWorkspaces::IVirtualDesktopBackend(parent)
        , m_compositor(compositor)
    {
    }

    bool connectToSource() override
    {
        return m_compositor != nullptr;
    }

    bool isReachable() const override
    {
        return m_compositor != nullptr;
    }

    void subscribe() override
    {
        m_subscribed = true;
        if (const auto snap = readSnapshot()) {
            m_published = snap->desktops;
        }
    }

    void unsubscribe() override
    {
        m_subscribed = false;
    }

    std::optional<Snapshot> readSnapshot() override
    {
        if (!m_compositor) {
            return std::nullopt;
        }
        Snapshot snap;
        snap.rows = 1;
        int pos = 0;
        for (const WorkspaceId wid : m_compositor->orderedWorkspaces()) {
            const WorkspaceCold* const wc = m_compositor->workspaces().cold(wid);
            if (!wc) {
                continue;
            }
            PhosphorWorkspaces::DesktopEntry entry;
            entry.position = pos++;
            entry.id = utf8ToQString(wc->uuid);
            entry.name = utf8ToQString(wc->name);
            snap.desktops.push_back(std::move(entry));
            if (wid == m_compositor->activeWorkspace()) {
                snap.currentId = utf8ToQString(wc->uuid);
            }
        }
        return snap;
    }

    void readSnapshotAsync(SnapshotCallback done) override
    {
        if (!done) {
            return;
        }
        // The row can change before the answer, so the answer reads it.
        QMetaObject::invokeMethod(
            this,
            [this, cb = std::move(done)]() {
                cb(readSnapshot());
            },
            Qt::QueuedConnection);
    }

    void setCurrentDesktop(const QString& desktopId) override
    {
        if (!m_compositor || desktopId.isEmpty()) {
            return;
        }
        const QByteArray utf8 = desktopId.toUtf8();
        const WorkspaceId wid =
            m_compositor->workspaceByUuid(std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())));
        if (wid.isValid()) {
            (void)m_compositor->activateWorkspace(wid);
        }
    }

    void createDesktop(uint /*position*/, const QString& name, AnswerCallback done) override
    {
        bool ok = false;
        if (m_compositor) {
            const QByteArray utf8 = name.toUtf8();
            const WorkspaceId wid = m_compositor->createWorkspace(
                std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())));
            ok = wid.isValid();
        }
        if (done) {
            QMetaObject::invokeMethod(
                this,
                [cb = std::move(done), ok]() {
                    cb(ok);
                },
                Qt::QueuedConnection);
        }
    }

    void removeDesktop(const QString& desktopId, AnswerCallback done) override
    {
        bool ok = false;
        if (m_compositor && !desktopId.isEmpty()) {
            const QByteArray utf8 = desktopId.toUtf8();
            const WorkspaceId wid = m_compositor->workspaceByUuid(
                std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())));
            if (wid.isValid()) {
                ok = m_compositor->removeWorkspace(wid);
            }
        }
        if (done) {
            QMetaObject::invokeMethod(
                this,
                [cb = std::move(done), ok]() {
                    cb(ok);
                },
                Qt::QueuedConnection);
        }
    }

    void setDesktopName(const QString& desktopId, const QString& name) override
    {
        if (!m_compositor || desktopId.isEmpty()) {
            return;
        }
        const QByteArray utf8 = desktopId.toUtf8();
        const WorkspaceId wid =
            m_compositor->workspaceByUuid(std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())));
        // The answer comes back through notifyWorkspacesUpdated().
        (void)m_compositor->setWorkspaceName(wid, name.toStdString());
    }

    void notifyWorkspaceChanged(WorkspaceId activeWorkspace)
    {
        if (!m_subscribed || !m_compositor) {
            return;
        }
        if (const WorkspaceCold* const wc = m_compositor->workspaces().cold(activeWorkspace)) {
            Q_EMIT currentChanged(utf8ToQString(wc->uuid));
        }
    }

    /// Sends each change of the row since the last call. One pass can create and remove workspaces, and a new order or
    /// name keeps the count, so the count alone does not tell the engine what changed.
    void notifyWorkspacesUpdated()
    {
        if (!m_subscribed || !m_compositor) {
            return;
        }
        if (m_publishing) {
            m_publishAgain = true;
            return;
        }
        m_publishing = true;
        do {
            m_publishAgain = false;
            publishRow();
        } while (m_publishAgain);
        m_publishing = false;
    }

private:
    void publishRow()
    {
        const QList<PhosphorWorkspaces::DesktopEntry> next = readSnapshot()->desktops;
        QStringList nextIds;
        for (const auto& entry : next) {
            nextIds.append(entry.id);
        }
        // The list as the engine has it after each signal.
        QStringList live;
        QHash<QString, QString> names;
        for (const auto& entry : std::as_const(m_published)) {
            live.append(entry.id);
            names.insert(entry.id, entry.name);
        }
        m_published = next;
        const QStringList before = live;
        for (const QString& id : before) {
            if (!nextIds.contains(id)) {
                live.removeAll(id);
                Q_EMIT desktopRemoved(id);
            }
        }
        for (const auto& entry : next) {
            const auto at = live.indexOf(entry.id);
            if (at < 0) {
                live.insert(entry.position, entry.id);
                Q_EMIT desktopCreated(entry.id, entry.position, entry.name);
            } else if (at != entry.position || names.value(entry.id) != entry.name) {
                live.move(at, entry.position);
                Q_EMIT desktopDataChanged(entry.id, entry.position, entry.name);
            }
        }
        Q_EMIT countChanged(static_cast<int>(next.size()));
    }

    Compositor* m_compositor = nullptr;
    bool m_subscribed = false;
    bool m_publishing = false;
    bool m_publishAgain = false;
    /// The row that the last signals describe.
    QList<PhosphorWorkspaces::DesktopEntry> m_published;
};

// ── PlacementController ──────────────────────────────────────────────────────

PlacementController::PlacementController(Compositor* compositor, PlacementControllerOptions options, QObject* parent)
    : QObject(parent)
    , m_compositor(compositor)
    , m_options(std::move(options))
    , m_host(compositor, this)
    , m_appearanceEvaluator(m_ruleSet)
    , m_verdictEvaluator(m_ruleSet)
    , m_openingEvaluator(m_ruleSet)
    , m_decorationExclusionEvaluator(m_decorationExclusionRules)
{
    const auto readModesAgain = [this]() {
        m_layoutModes.clear();
        queueZoneFrames();
    };
    QObject::connect(this, &PlacementController::workspaceLayoutModeChanged, this, readModesAgain);
    QObject::connect(this, &PlacementController::runningLayoutModesChanged, this, readModesAgain);
}

PlacementController::~PlacementController()
{
    stop();
}

PhosphorEngine::ResizeEdges PlacementController::toResizeEdges(std::uint32_t xdgEdges) noexcept
{
    PhosphorEngine::ResizeEdges edges;
    if ((xdgEdges & XDG_TOPLEVEL_RESIZE_EDGE_LEFT) != 0) {
        edges |= PhosphorEngine::ResizeEdge::Left;
    }
    if ((xdgEdges & XDG_TOPLEVEL_RESIZE_EDGE_RIGHT) != 0) {
        edges |= PhosphorEngine::ResizeEdge::Right;
    }
    if ((xdgEdges & XDG_TOPLEVEL_RESIZE_EDGE_TOP) != 0) {
        edges |= PhosphorEngine::ResizeEdge::Top;
    }
    if ((xdgEdges & XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM) != 0) {
        edges |= PhosphorEngine::ResizeEdge::Bottom;
    }
    return edges;
}

bool PlacementController::start()
{
    if (m_running) {
        return true;
    }
    if (!m_compositor) {
        return false;
    }

    if (!m_options.appDirectoryName.isEmpty()) {
        PhosphorPaths::setAppDirectoryName(m_options.appDirectoryName);
    }
    ensurePlacementHostInitialized();
    m_appearanceEvaluator.useEvaluatorScope(
        PhosphorEngineRules::evaluatorScope(PhosphorEngineRules::Scope::Appearance));
    m_verdictEvaluator.useEvaluatorScope(PhosphorEngineRules::evaluatorScope(PhosphorEngineRules::Scope::Verdict));
    m_openingEvaluator.useEvaluatorScope(PhosphorEngineRules::evaluatorScope(PhosphorEngineRules::Scope::Placement));
    m_decorationExclusionEvaluator.setTerminalActionScope({
        QString(PhosphorEngineRules::ActionType::Exclude),
        QString(PhosphorEngineRules::ActionType::ExcludeDecorations),
    });

    auto screenSource = std::make_unique<PhosphorPhysicalScreenSource>(m_compositor);
    m_screenSource = screenSource.get();
    auto panelSource = std::make_unique<PhosphorPanelSource>(m_compositor);
    m_panelSource = panelSource.get();
    auto desktopBackend = std::make_unique<PhosphorVirtualDesktopBackend>(m_compositor);
    m_desktopBackend = desktopBackend.get();

    PhosphorEngineRuntime::EngineRuntime::Platform platform;
    if (m_options.enableInProcessOverlays && m_options.gpuDevice && m_options.renderer) {
        m_overlayManager =
            std::make_unique<InProcessOverlayManager>(m_compositor, m_options.gpuDevice, m_options.renderer, this);
        m_overlayManager->start();
        platform.layerShell = m_overlayManager->createTransport();
        platform.presentation = m_overlayManager->createPresentationHost();
    } else {
        platform.layerShell = std::make_unique<DisabledLayerShellTransport>();
    }
    platform.panels = std::move(panelSource);
    platform.physicalScreens = std::move(screenSource);
    platform.useGeometrySensors = false;
    // reportMinSizeIfChanged() reports each change of a view's minimum at once, floating or tiled.
    platform.liveMinSizeReports = true;
    platform.desktops = std::move(desktopBackend);
    Compositor* const comp = m_compositor;
    platform.shortcutBackends = [comp]() -> std::unique_ptr<PhosphorShortcuts::IBackend> {
        return std::make_unique<PhosphorShortcutBackend>(comp, unhandledShortcuts());
    };
    platform.idleSource = [comp]() -> std::unique_ptr<PhosphorEngineRuntime::IIdleSource> {
        return std::make_unique<PhosphorIdleSource>(comp);
    };
    platform.publishCurveRegistry = &PhosphorAnimation::PhosphorCurve::setDefaultRegistry;
    platform.hostCapabilities = m_options.hostCapabilities;
    platform.pluginSearchDirs = m_options.pluginSearchDirs;
    platform.appPrivatePluginDir =
        m_options.appPrivatePluginDir.isEmpty() ? resolvePlacementPluginDir() : m_options.appPrivatePluginDir;
    platform.discoverModePlugins = m_options.discoverModePlugins;
    platform.modePlugins = m_options.modePlugins;
    PhosphorAnimation::QtQuickClockManager::setDefaultManager(&m_clockManager);

    m_runtime = std::make_unique<PhosphorEngineRuntime::EngineRuntime>(std::move(platform), this);
    m_runtime->setFileReloadEnabled(m_engineFileReload);
    m_runtime->setFileMessagesHeld(m_engineFileMessagesHeld);
    QObject::connect(m_runtime.get(), &PhosphorEngineRuntime::EngineRuntime::settingsFileMistake, this,
                     &PlacementController::engineFileMistake);
    m_workspaceHost = std::make_unique<CompositorWorkspaceHost>(m_compositor);
    m_runtime->setWorkspaceHost(m_workspaceHost.get());
    PhosphorApps::ActivationTokenProvider tokenProvider = m_options.activationTokenProvider;
    PhosphorApps::ActivationTokenRevoker tokenRevoker = m_options.activationTokenRevoker;
    if (!tokenProvider && comp) {
        tokenProvider = [comp](const QString& appId) {
            return QString::fromStdString(comp->xdgActivation().createTokenForCommand(appId.toStdString()));
        };
        if (!tokenRevoker) {
            tokenRevoker = [comp](const QString& token) {
                comp->xdgActivation().revokeToken(token.toStdString());
            };
        }
    }
    m_hostApps = std::make_unique<PhosphorApps>(
        m_options.childProcessEnvironment, m_options.editorLauncher, m_options.editorExecutableResolver,
        m_options.settingsExecutableResolver, std::move(tokenProvider), std::move(tokenRevoker));
    m_runtime->setHostApps(m_hostApps.get());
    if (!m_runtime->init()) {
        m_runtime->setHostApps(nullptr);
        m_runtime.reset();
        m_hostApps.reset();
        m_workspaceHost.reset();
        PhosphorAnimation::QtQuickClockManager::setDefaultManager(nullptr);
        if (m_overlayManager) {
            m_overlayManager->shutdown();
            m_overlayManager.reset();
        }
        m_screenSource = nullptr;
        m_panelSource = nullptr;
        m_desktopBackend = nullptr;
        return false;
    }
    if (auto* const service = m_runtime->settingsService()) {
        service->removeSettings(unappliedSettings());
    }
    m_shellCheatsheet =
        std::make_unique<ShellCheatsheet>(PhosphorIpc::IpcRouter::socketPathForApp(QStringLiteral("lambent")));
    m_runtime->setShellCheatsheet(m_shellCheatsheet.get());
    m_shellMessage =
        std::make_unique<ShellMessage>(PhosphorIpc::IpcRouter::socketPathForApp(QStringLiteral("lambent")));
    if (auto* const shortcuts = m_runtime->shortcutManager()) {
        // Connected before EngineRuntime::start() so the pending-move guard is active before handleFloat() runs.
        QObject::connect(shortcuts, &PhosphorEngineRuntime::ShortcutManager::toggleWindowFloatRequested, this,
                         [this]() {
                             m_floatToggleShortcutPrevHolders.push_back(m_floatTogglePendingMoveHolder);
                             if (!m_compositor) {
                                 return;
                             }
                             const ViewId active =
                                 m_compositor->activeView().isValid() ? m_compositor->activeView() : m_lastFocusedView;
                             if (!active.isValid()) {
                                 return;
                             }
                             const ViewId holder = tileHolderFor(active);
                             if (m_pendingOutputMoves.contains(holder.raw)) {
                                 m_floatTogglePendingMoveHolder = holder;
                             }
                         });
    }
    m_runtime->start();
    if (auto* const shortcuts = m_runtime->shortcutManager()) {
        // Connected after EngineRuntime::start() so the guard is restored right after handleFloat() returns.
        QObject::connect(shortcuts, &PhosphorEngineRuntime::ShortcutManager::toggleWindowFloatRequested, this,
                         [this]() {
                             if (!m_floatToggleShortcutPrevHolders.empty()) {
                                 m_floatTogglePendingMoveHolder = m_floatToggleShortcutPrevHolders.back();
                                 m_floatToggleShortcutPrevHolders.pop_back();
                             }
                         });
    }
    // The compositor must not stand still while another program holds the lock of a file. The engine saves the change
    // later.
    PhosphorFsLoader::FileLock::setDefaultTimeout(std::chrono::milliseconds(100));
    m_runtime->setSaveRetryInterval(std::chrono::seconds(1));
    // Without a delay: the compositor changes this state itself, so each change is meant.
    m_runtime->windowTracker()->setMinimizeFloatPolicy(/*enabled=*/true, /*minimizeDebounceMs=*/0,
                                                       /*unminimizeGraceMs=*/0);
    m_runtime->windowTracker()->setWaitingScreenResolver([this](const QString& windowId) {
        return waitingScreenOf(windowId);
    });
    m_runtime->windowTracker()->setWindowScreenResolver([this](const QString& windowId) {
        return windowScreenOf(windowId);
    });
    noteRecordsOfLastSession();

    m_host.setCanonicalIdResolver([this](ViewId vid) {
        return canonicalIdForView(vid);
    });
    m_transport = std::make_unique<PhosphorEngineRuntime::EnginePlacementTransport>(m_runtime.get(), this);
    m_decorationManager = std::make_unique<PhosphorCompositor::DecorationManager>(m_host, this);
    m_dragTracker = std::make_unique<PhosphorCompositor::PlacementDragTracker>(&m_host, this);
    m_host.addObserver(m_dragTracker.get());

    const auto transportReady = [this]() -> bool {
        return m_running && m_transport && !m_transport->isDetached();
    };
    const auto managedPred = [this](const QString& screenId) -> bool {
        return isManagedScreen(screenId);
    };

    m_snapAssistHandler = std::make_unique<PhosphorCompositor::PlacementSnapAssistHandler>(&m_host, m_transport.get());
    m_snapAssistHandler->setReadyCheck(transportReady);
    m_snapAssistHandler->setHandleResolver([](const PhosphorCompositor::WindowSnapshot& snap) {
        return QString::number(snap.id.value);
    });
    if (auto* settings = m_runtime->settings()) {
        m_snapAssistHandler->setEnabled(settings->snapAssistEnabled());
    }

    m_snapHandler = std::make_unique<PhosphorCompositor::PlacementSnapHandler>(&m_host, m_transport.get());
    m_snapHandler->setReadyCheck(transportReady);
    m_snapHandler->setManagedScreenPredicate(managedPred);
    m_snapHandler->setSnappedWindowPredicate([this](const QString& canonicalId) {
        if (!m_runtime || !m_runtime->windowTracker() || canonicalId.isEmpty()) {
            return false;
        }
        return !m_runtime->windowTracker()->getZoneForWindow(canonicalId).isEmpty();
    });
    m_snapHandler->setTiledOwnedPredicate([this](const QString& canonicalId) {
        return !canonicalId.isEmpty() && isViewManagedByPlacement(resolveViewByWindowId(canonicalId));
    });

    m_screenChangeHandler =
        std::make_unique<PhosphorCompositor::PlacementScreenChangeHandler>(&m_host, m_transport.get(), this);
    m_screenChangeHandler->setReadyCheck(transportReady);
    m_screenChangeHandler->setManagedScreenPredicate(managedPred);
    m_host.addObserver(m_screenChangeHandler.get());

    m_tilingHandler = std::make_unique<PhosphorCompositor::PlacementTilingHandler>(&m_host, m_transport.get());
    m_tilingHandler->setReadyCheck(transportReady);
    m_tilingHandler->setWindowResolver([this](const QString& windowId) {
        // The engine names a tab group by its first tab. The state and the place are those of the tab that shows.
        const ViewId vid = resolveViewByWindowId(windowId);
        return PhosphorHost::toWindowId(m_compositor ? m_compositor->shownTabFor(vid) : vid);
    });

    if (auto* ts = m_runtime->tilingService()) {
        m_tilingHandler->setManagedScreens(ts->managedScreens());
    }
    if (auto* ss = m_runtime->scrollingService()) {
        m_tilingHandler->setScrollingScreens(ss->scrollingScreens());
    }

    // Register this in-process compositor bridge over EnginePlacementTransport (zero D-Bus hop).
    m_transport->sendOneWay(
        QString(PhosphorProtocol::Service::Interface::CompositorBridge), QStringLiteral("registerBridge"),
        QVariantList{
            QStringLiteral("phosphor"),
            QString::number(PhosphorProtocol::Service::ApiVersion),
            QStringList{QStringLiteral("atomic-transactions"), QStringLiteral("interactive-resize")},
        });
    m_runtime->compositorConnected(QStringLiteral("phosphor"));

    m_ipcHost = std::make_unique<PhosphorPlacementIpc::PlacementIpcHost>(
        m_runtime.get(),
        PhosphorPlacementIpc::HostOptions{.mode = PhosphorPlacementIpc::HostOptions::Mode::InProcessCompositor,
                                          .hostName = QStringLiteral("phosphor"),
                                          .hostVersion = QStringLiteral(PHOSPHOR_VERSION_STRING)});
    m_ipcHost->setSessionLocked(m_compositor->isSessionLocked());

    if (m_overlayManager) {
        m_overviewView = std::make_unique<OverviewView>(this, m_compositor, m_overlayManager.get());
        QObject::connect(m_overlayManager.get(), &InProcessOverlayManager::frameStarting, m_overviewView.get(),
                         &OverviewView::sync);
        QTimer::singleShot(0, m_overviewView.get(), &OverviewView::prepare);
        m_switcherView = std::make_unique<SwitcherView>(m_compositor, m_overlayManager.get(), m_overviewView.get());
        QObject::connect(m_overlayManager.get(), &InProcessOverlayManager::frameStarting, m_switcherView.get(),
                         &SwitcherView::sync);
    }

    initEffectsRuntime();
    connectRuntimeSignals();
    applyAnimationSetting();
    syncFacetSettingsToEffects();
    reloadWindowRules();

    m_compositor->setPlacementObserver(PlacementObserver{
        .userData = this,
        .onOutputAdded = &PlacementController::cbOutputAdded,
        .onOutputUpdated = &PlacementController::cbOutputUpdated,
        .onOutputAboutToBeRemoved = &PlacementController::cbOutputAboutToBeRemoved,
        .onOutputRemoved = &PlacementController::cbOutputRemoved,
        .onOutputWorkAreaChanged = &PlacementController::cbOutputWorkAreaChanged,
        .onViewOpening = &PlacementController::cbViewOpening,
        .onViewMapped = &PlacementController::cbViewMapped,
        .onViewUnmapped = &PlacementController::cbViewUnmapped,
        .onViewDestroyed = &PlacementController::cbViewDestroyed,
        .onViewGeometryChanged = &PlacementController::cbViewGeometryChanged,
        .onLayoutEndedByOrder = &PlacementController::cbLayoutEndedByOrder,
        .onViewOutputOrderAboutToRun = &PlacementController::cbViewOutputOrderAboutToRun,
        .onViewOutputOrderFinished = &PlacementController::cbViewOutputOrderFinished,
        .onViewGeometryChosen = &PlacementController::cbViewGeometryChosen,
        .onViewJoinedTabGroup = &PlacementController::cbViewJoinedTabGroup,
        .onViewFocusChanged = &PlacementController::cbViewFocusChanged,
        .onOverviewZone = &PlacementController::cbOverviewZone,
        .onActiveOutputChanged = &PlacementController::cbActiveOutputChanged,
        .onViewMetadataChanged = &PlacementController::cbViewMetadataChanged,
        .onViewStateChanged = &PlacementController::cbViewStateChanged,
        .onViewFloatChosen = &PlacementController::cbViewFloatChosen,
        .onViewSizeHintsChanged = &PlacementController::cbViewSizeHintsChanged,
        .isViewManagedByPlacement = &PlacementController::cbIsViewManagedByPlacement,
        .viewCrop = &PlacementController::cbViewCrop,
        .stripPlaces = &PlacementController::cbStripPlaces,
        .onViewMoveResizeStarted = &PlacementController::cbViewMoveResizeStarted,
        .onViewMoveResizeUpdated = &PlacementController::cbViewMoveResizeUpdated,
        .onViewMoveResizeFinished = &PlacementController::cbViewMoveResizeFinished,
        .onLayoutTransactionCompleted = &PlacementController::cbLayoutTransactionCompleted,
        .onFrameFinished = &PlacementController::cbFrameFinished,
        .onWorkspaceChanged = &PlacementController::cbWorkspaceChanged,
        .onWorkspacesUpdated = &PlacementController::cbWorkspacesUpdated,
        .onSessionLockedChanged = &PlacementController::cbSessionLockedChanged,
        .onWindowSwitchChanged = &PlacementController::cbWindowSwitchChanged,
        .workspaceHasSettings = &PlacementController::cbWorkspaceHasSettings,
        .onWorkspaceLayoutModeChanged = &PlacementController::cbWorkspaceLayoutModeChanged,
        .onLayoutModeKey =
            [](void* self, WorkspaceId workspace, OutputId output, const WorkspaceLayoutMode* mode,
               std::string_view scriptId) {
                return static_cast<PlacementController*>(self)->handleLayoutModeKey(workspace, output, mode, scriptId);
            },
        .isLayoutModeEnabled =
            [](void* self, WorkspaceLayoutMode mode) {
                return static_cast<PlacementController*>(self)->isLayoutModeEnabled(mode);
            },
        .isWorkspaceLayoutModeSaved = &PlacementController::cbIsWorkspaceLayoutModeSaved,
        .onTabGroupsChanged = &PlacementController::cbTabGroupsChanged,
        .onPortalsChanged = &PlacementController::cbPortalsChanged,
        .onScratchpadsChanged = &PlacementController::cbScratchpadsChanged,
        .onActivationRequested = &PlacementController::cbActivationRequested,
        .onPointerSwipeBegin = &PlacementController::cbPointerSwipeBegin,
        .onPointerSwipeUpdate = &PlacementController::cbPointerSwipeUpdate,
        .onPointerSwipeEnd = &PlacementController::cbPointerSwipeEnd,
        .onPointerPinchBegin = &PlacementController::cbPointerPinchBegin,
        .onPointerPinchUpdate = &PlacementController::cbPointerPinchUpdate,
        .onPointerPinchEnd = &PlacementController::cbPointerPinchEnd,
        .onPointerHoldBegin = &PlacementController::cbPointerHoldBegin,
        .onPointerHoldEnd = &PlacementController::cbPointerHoldEnd,
        .onPointerGestureCancelled = &PlacementController::cbPointerGestureCancelled,
    });

    syncInitialOutputsAndViews();
    m_running = true;
    m_layoutModes.clear();
    m_stripCrops.reset();
    m_parts.clear();
    if (auto* const screens = m_runtime->screenManager()) {
        QObject::connect(screens, &PhosphorScreens::ScreenManager::virtualScreensChanged, this,
                         [this](const QString& screenId) {
                             m_stripCrops.reset();
                             if (!m_parts.contains(screenId)) {
                                 m_parts.insert(screenId, {}); // It had no split before this change.
                             }
                             handleSplitChanged(screenId);
                             reevaluateAllWindowRules();
                         });
        QObject::connect(screens, &PhosphorScreens::ScreenManager::virtualScreenRegionsChanged, this,
                         [this](const QString& screenId) {
                             m_stripCrops.reset();
                             forgetStripsOfMovedParts(outputIdForScreenId(screenId));
                             reevaluateAllWindowRules();
                         });
        // The engine moves the lists to the new name of the monitor.
        QObject::connect(screens, &PhosphorScreens::ScreenManager::screenIdentifierChanged, this,
                         [this, screens](const QString& oldId, const QString& newId) {
                             m_stripCrops.reset();
                             const auto rename = [&](QHash<QString, PhosphorZones::AssignmentEntry>& entries) {
                                 if (entries.contains(oldId)) {
                                     entries.insert(newId, entries.take(oldId));
                                 }
                             };
                             for (auto& [workspace, given] : m_givenModes) {
                                 rename(given);
                             }
                             const QString oldPart = oldId + PhosphorIdentity::VirtualScreenId::Separator;
                             for (auto& [workspace, places] : m_givenOff) {
                                 QSet<QString> renamed;
                                 for (const QString& place : std::as_const(places)) {
                                     const bool isOld = place == oldId || place.startsWith(oldPart);
                                     renamed.insert(isOld ? newId + place.sliced(oldId.size()) : place);
                                 }
                                 places = renamed;
                             }
                             m_parts.remove(oldId);
                             m_parts.insert(newId,
                                            screens->hasVirtualScreens(newId) ? screens->virtualScreenIdsFor(newId)
                                                                              : QStringList{});
                         });
        for (const OutputId oid : m_compositor->outputs().ids()) {
            handleSplitChanged(screenIdForOutput(oid));
        }
        // The split of a monitor that is away can change too.
        for (const QString& screenId : m_runtime->settings()->virtualScreenConfigs().keys()) {
            handleSplitChanged(screenId);
        }
    }
    m_rowSize = m_compositor->orderedWorkspaces().size();
    noteShownWorkspaces();
    reportScreenDesktops();
    syncTabGroupTiles();
    reapplyLayoutModes();
    // The tiled states follow the answers of placement, which the observer gives from here. The configures of the
    // layouts above carry them, and this sends them to the other views.
    syncTiledStates();
    queueZoneFrames();
    return true;
}

void PlacementController::stop()
{
    if (!m_running && !m_runtime) {
        return;
    }
    m_running = false;
    m_forgotClosedWindows = false;
    m_layoutModes.clear();
    m_stripCrops.reset();
    m_tileHolders.clear();
    m_pendingGestureConfig.reset();
    cancelActiveTouchpadGesture();
    resetTouchpadGestureState();

    if (m_runtime && m_runtime->windowTracker()) {
        if (m_activeResizeSession.has_value()) {
            m_runtime->windowTracker()->cancelInteractiveResize(*m_activeResizeSession);
        }
        m_runtime->windowTracker()->setWindowScreenResolver({});
        m_runtime->windowTracker()->setWaitingScreenResolver({});
    }
    m_activeResizeSession.reset();
    m_activeResizeView = {};
    m_preResizeViews.clear();
    m_skippedTiles.clear();
    m_pendingInteractiveResizeFrames.clear();
    m_lastProposedResizeFrames.clear();
    m_inFlightResizeTxId = 0;
    m_lastResizeTxFrame = 0;
    if (m_compositor) {
        m_compositor->setPlacementObserver(PlacementObserver{});
    }
    shutdownEffectsRuntime();
    if (m_compositor) {
        const QScopedValueRollback<bool> guard(m_applyingRuleState, true);
        for (const std::uint64_t raw : std::as_const(m_liveViews)) {
            const ViewId vid{raw};
            if (m_compositor->views().alive(vid)) {
                (void)m_compositor->setViewOpacity(vid, 1.0f);
                (void)m_compositor->setViewScrollFactor(vid, 1.0f);
                (void)m_compositor->setViewKeepPlacement(vid, false);
                (void)m_compositor->setViewAnimationsExcluded(vid, false);
                (void)m_compositor->setViewDecorationsExcluded(vid, false);
                m_compositor->setViewZoneFrame(vid, false);
            }
        }
        for (auto it = m_preRuleLayers.cbegin(); it != m_preRuleLayers.cend(); ++it) {
            const ViewId vid{it.key()};
            if (m_compositor->views().alive(vid)) {
                (void)m_compositor->setViewKeepAbove(vid, it.value().keepAbove);
                (void)m_compositor->setViewKeepBelow(vid, it.value().keepBelow);
            }
        }
    }
    m_liveViews.clear();
    // No observer erases these rows after stop(), so they go now.
    m_viewIdTexts.clear();
    m_outputNameTexts.clear();
    m_viewLastScreen.clear();
    m_viewsWithoutScreen.clear();
    m_waitingRules.clear();
    m_ruleScreens.clear();
    m_reportedFrames.clear();
    m_reportedMinSizes.clear();
    m_pendingEngineScreen.clear();
    m_placementOrderEpoch.clear();
    m_pendingOutputMoves.clear();
    m_userCrossedFromDuringSettle.clear();
    m_pendingDropCrossings.clear();
    m_activeUserOutputOrders.clear();
    m_floatTogglePendingMoveHolder = {};
    m_floatToggleShortcutPrevHolders.clear();
    m_suppressUserOrderTracking = false;
    m_applyingSettleVerdicts = false;
    m_floatingViews.clear();
    m_refusedFloats.clear();
    m_floatsOfBefore.clear();
    m_dialogFloats.clear();
    m_reportsFloatsInView = false;
    m_skippedHiddenTiles.clear();
    m_releasedTiles.clear();
    m_fullscreenViews.clear();
    m_minimizedViews.clear();
    m_unmappedOwnFrames.clear();
    m_openingPlaces.clear();
    m_recordsOfLastSession.clear();
    m_usedRecord.clear();
    m_maximizedViews.clear();
    m_maximizedByStrip.clear();
    m_preRuleLayers.clear();
    for (const std::uint64_t raw : std::as_const(m_ruledBorders)) {
        if (ViewHot* const vh = m_compositor ? m_compositor->views().hot(ViewId{raw}) : nullptr) {
            vh->borderHiddenByRule = false;
        }
    }
    m_ruledBorders.clear();
    m_windowProperties.clear();
    m_lastFocusedView = {};
    m_ruleSet.clear();
    m_decorationExclusionRules.clear();
    m_appearanceEvaluator.clearCache();
    m_verdictEvaluator.clearCache();
    m_openingEvaluator.clearCache();
    m_decorationExclusionEvaluator.clearCache();
    if (m_tilingHandler) {
        m_tilingHandler->clear();
        m_tilingHandler.reset();
    }
    if (m_screenChangeHandler) {
        m_host.removeObserver(m_screenChangeHandler.get());
        m_screenChangeHandler->stop();
        m_screenChangeHandler.reset();
    }
    m_snapAssistHandler.reset();
    if (m_snapHandler) {
        m_snapHandler->clear();
        m_snapHandler.reset();
    }
    if (m_decorationManager) {
        m_decorationManager->restoreAll();
        m_decorationManager.reset();
    }
    if (m_dragTracker) {
        m_host.removeObserver(m_dragTracker.get());
        m_dragTracker->reset();
        m_dragTracker.reset();
    }
    m_host.setCanonicalIdResolver({});
    m_ipcHost.reset();
    m_switcherView.reset();
    m_overviewView.reset();
    m_offWorkspaces.clear();
    m_usedWorkspaces.clear();
    m_parts.clear();
    m_unsavedModeWorkspaces.clear();
    m_givenModes.clear();
    m_waitingModes.clear();
    m_givenOff.clear();
    m_outputOfWorkspace.clear();
    m_outputsWithModes.clear();
    if (m_transport) {
        m_transport->detach();
        m_transport.reset();
    }
    if (m_runtime) {
        // There is no later try after this one.
        PhosphorFsLoader::FileLock::setDefaultTimeout(
            std::chrono::milliseconds(PhosphorFsLoader::FileLock::DefaultTimeoutMs));
        m_runtime->stop();
        m_runtime->setHostApps(nullptr);
        m_runtime->setShellCheatsheet(nullptr);
        m_runtime.reset();
        m_shellCheatsheet.reset();
        m_shellMessage.reset();
        m_hostApps.reset();
        m_workspaceHost.reset();
    }
    PhosphorAnimation::QtQuickClockManager::setDefaultManager(nullptr);
    if (m_overlayManager) {
        m_overlayManager->shutdown();
        m_overlayManager.reset();
    }
    m_screenSource = nullptr;
    m_panelSource = nullptr;
    m_desktopBackend = nullptr;
}

void PlacementController::provideRunningWindows()
{
    if (!m_compositor || !m_runtime) {
        return;
    }
    namespace Decisions = PhosphorCompositor::RunningWindowsDecisions;
    Decisions::RowFilter filter;
    Decisions::PayloadBudget budget(PhosphorProtocol::Service::MaxRunningWindowsPayloadBytes);
    QJsonArray rows;
    // The titles are private behind the lock screen, also for a client that asked before the lock.
    const std::span<const ViewId> views = m_compositor->isSessionLocked()
        ? std::span<const ViewId>()
        : std::span<const ViewId>(m_compositor->stackingOrder());
    for (const ViewId vid : views | std::views::reverse) {
        const ViewHot* const hot = m_compositor->views().hot(vid);
        const ViewCold* const cold = m_compositor->views().cold(vid);
        if (!hot || !cold || !hot->mapped) {
            continue;
        }
        const QString appId = QString::fromStdString(cold->appId);
        const Decisions::Row row = Decisions::makeRow(appId, QString::fromStdString(cold->title), appId);
        if (!filter.admits(row)) {
            continue;
        }
        const QJsonObject json = Decisions::toJson(row);
        if (budget.take(QJsonDocument(json).toJson(QJsonDocument::Compact).size())) {
            filter.record(row);
            rows.append(json);
        }
    }
    m_runtime->settingsService()->provideRunningWindows(
        QString::fromUtf8(QJsonDocument(rows).toJson(QJsonDocument::Compact)));
}

void PlacementController::connectRuntimeSignals()
{
    if (!m_runtime) {
        return;
    }

    // An engine sends no tile for a window that the user moves, and nothing at all when it has no other tile. The
    // scrolling engine also tells of no change that only the settings or the work area cause.
    const auto watchLayoutOf = [this](PhosphorEngine::PlacementEngineBase* engine) {
        if (engine) {
            QObject::connect(engine, &PhosphorEngine::PlacementEngineBase::placementChanged, this,
                             &PlacementController::noteLayoutChange);
            // A rule can choose the mode from the number of tiles.
            QObject::connect(engine, &PhosphorEngine::PlacementEngineBase::placementChanged, this, [this] {
                m_layoutModes.clear();
            });
            QObject::connect(engine, &PhosphorEngine::PlacementEngineBase::windowsReleased, this,
                             [this, engine](const QStringList& windowIds) {
                                 noteReleasedTiles(windowIds, engine->engineId());
                             });
        }
    };
    watchLayoutOf(m_runtime->autotileEngine());
    watchLayoutOf(m_runtime->scrollEngine());
    if (const auto* const registry = m_runtime->modeRegistry()) {
        QObject::connect(registry, &PhosphorEngine::PlacementModeRegistry::registryChanged, this,
                         &PlacementController::runningLayoutModesChanged);
    }
    if (const auto* const layouts = m_runtime->layoutManager()) {
        // A choice for this session changes no rule.
        QObject::connect(layouts, &PhosphorZones::LayoutRegistry::layoutAssigned, this,
                         &PlacementController::runningLayoutModesChanged);
    }
    if (auto* const settings = m_runtime->settings()) {
        QObject::connect(settings, &PhosphorEngineRuntime::ISettings::settingsChanged, this, [this] {
            noteLayoutChange({});
        });
    }
    if (auto* const service = m_runtime->settingsService()) {
        QObject::connect(service, &PhosphorEngineRuntime::SettingsService::runningWindowsRequested, this,
                         &PlacementController::provideRunningWindows);
    }

    if (auto* const engine = m_runtime->autotileEngine()) {
        engine->setHiddenLeftOutProvider([self = QPointer<PlacementController>(this)] {
            return self ? self->windowIdsWithoutPlaceInView() : QStringList{};
        });
    }
    if (auto* tiling = m_runtime->tilingService()) {
        QObject::connect(tiling, &PhosphorEngineRuntime::TilingService::hiddenWindowsTileRequested, this,
                         &PlacementController::applyHiddenTiles);
        QObject::connect(
            tiling, &PhosphorEngineRuntime::TilingService::windowsTileRequested, this,
            [this](PhosphorProtocol::TileRequestList requests) {
                // The engine can hold a batch until the workspace shows. A window of it can float since.
                requests.removeIf([this](const auto& request) {
                    auto* const windows = m_runtime ? m_runtime->windowTracker() : nullptr;
                    return windows && !request.floating && windows->isWindowFloating(request.windowId);
                });
                if (!m_compositor || !m_tilingHandler || requests.isEmpty()) {
                    return;
                }
                for (const auto& request : requests) {
                    noteLayoutChange(request.screenId);
                }
                PhosphorCompositor::TilingBatchPlanOptions options;
                // The end of the resize needs the tile of the resized window too.
                options.skipInteractiveGesture = !m_activeResizeSession.has_value();
                const PhosphorCompositor::TilingBatchPlan plan = m_tilingHandler->planTileBatch(requests, options);
                m_gestureMissedTile = m_gestureMissedTile || plan.skippedGestureCount > 0;
                (void)m_tilingHandler->commitPlannedMembership(plan);
                syncTiledStates();
                const QPointer<PlacementController> self(this);
                for (const auto& fl : plan.floats) {
                    if (!self || !m_running || !m_compositor) {
                        return;
                    }
                    if (fl.windowId.isValid()) {
                        applyEngineFloatingState(PhosphorHost::toViewId(fl.windowId), true);
                    }
                }
                if (!self || !m_running || !m_compositor) {
                    return;
                }
                OutputId activeResizeOutput;
                if (m_activeResizeSession.has_value() && m_activeResizeView.isValid()) {
                    // The resized tile can have most of its area on another output now.
                    activeResizeOutput = m_activeResizeOutput;
                }
                std::vector<LayoutTransactionTarget> targets;
                targets.reserve(static_cast<std::size_t>(plan.tiles.size()));
                std::vector<ViewId> notHeardByStrip;
                for (const auto& tile : plan.tiles) {
                    const ViewId vid = PhosphorHost::toViewId(tile.windowId);
                    if (!m_compositor->views().hot(vid)) {
                        continue;
                    }
                    // The engine names a tab group by its first tab, and another tab can show later.
                    const ViewId named = resolveViewByWindowId(tile.canonicalId);
                    const ViewId holder = named.isValid() ? named : vid;
                    if (!m_applyingSettleVerdicts && !tile.screenId.isEmpty()) {
                        if (const auto pendingIt = m_pendingOutputMoves.constFind(holder.raw);
                            pendingIt != m_pendingOutputMoves.cend()
                            && (!pendingIt->preMoveScreen.isEmpty() || !pendingIt->preMoveEngineScreen.isEmpty())) {
                            const bool matchesPreMove = !pendingIt->preMoveScreen.isEmpty()
                                && PhosphorIdentity::VirtualScreenId::samePhysical(tile.screenId,
                                                                                   pendingIt->preMoveScreen);
                            const bool matchesPreEngine = !pendingIt->preMoveEngineScreen.isEmpty()
                                && PhosphorIdentity::VirtualScreenId::samePhysical(tile.screenId,
                                                                                   pendingIt->preMoveEngineScreen);
                            if (matchesPreMove || matchesPreEngine) {
                                continue;
                            }
                            cancelPendingOutputMove(holder, /*markTouched=*/true,
                                                    /*deferCrossingFromPreMove=*/false,
                                                    /*clearDeferred=*/true);
                        } else if (m_screenChangeHandler && m_screenChangeHandler->isScreenChangeInProgress()) {
                            const QString crossedFrom = m_userCrossedFromDuringSettle.value(holder.raw);
                            if (!crossedFrom.isEmpty()
                                && PhosphorIdentity::VirtualScreenId::samePhysical(tile.screenId, crossedFrom)) {
                                const QString liveScreen = screenIdForView(m_compositor->shownTabFor(holder));
                                if (!liveScreen.isEmpty()
                                    && !PhosphorIdentity::VirtualScreenId::samePhysical(liveScreen, tile.screenId)) {
                                    continue;
                                }
                            }
                        }
                    }
                    if (!takeMaximizeOfStrip(vid, tile.screenId, tile.maximizedToEdges)) {
                        notHeardByStrip.push_back(vid);
                    }
                    if (!self || !m_running || !m_compositor) {
                        return;
                    }
                    const ViewHot* const vh = m_compositor->views().hot(vid);
                    if (!vh) {
                        continue;
                    }
                    const QRect& r = tile.targetRect;
                    const RectI frame{r.x(), r.y(), r.width(), r.height()};
                    if (m_activeResizeSession.has_value()
                        && ((activeResizeOutput.isValid()
                             && (vh->output == activeResizeOutput
                                 || (!tile.screenId.isEmpty()
                                     && outputIdForScreenId(tile.screenId) == activeResizeOutput)))
                            || vid == m_activeResizeView)) {
                        m_skippedTiles.insert(holder.raw, SkippedTile{frame, tile.screenId});
                        continue;
                    }
                    m_skippedTiles.remove(holder.raw);
                    targets.push_back(tileTarget(vid, frame, tile.screenId));
                }
                if (!m_activeResizeSession.has_value()) {
                    takeSkippedTiles(targets);
                }
                if (m_motionRuntime && !targets.empty()) {
                    std::vector<StripId> seeded;
                    for (const auto& req : requests) {
                        if (!req.validationError().isEmpty() || req.floating || req.viewDelta == 0
                            || req.screenId.isEmpty()) {
                            continue;
                        }
                        const OutputId oid = outputIdForScreenId(req.screenId);
                        const StripId strip = stripOf(oid, req.screenId);
                        if (!oid.isValid() || (activeResizeOutput.isValid() && oid == activeResizeOutput)
                            || std::ranges::contains(seeded, strip)) {
                            continue;
                        }
                        seeded.push_back(strip);
                        if (m_gesturePanActive && strip == stripOf(m_gestureOutput, m_gestureScreenId)) {
                            cancelActiveTouchpadGesture();
                        }
                        const OutputHot* const oh = m_compositor->outputs().hot(oid);
                        const RectI part = partArea(req.screenId);
                        const RectI whole = oh ? oh->workArea() : RectI{};
                        const RectI workArea = part.isEmpty() ? whole : whole.intersected(part);
                        const bool vertical = scrollAxisVerticalForScreen(req.screenId);
                        // The overview has its own scroll position. Without this, the strip would
                        // still move when the overview is closed.
                        const WorkspaceStreamMode shown = m_compositor->workspaceStream().mode;
                        const bool isAnimated = !req.viewImmediate && m_compositor->effectsConfig().animationsEnabled;
                        const std::array<std::int32_t, 2> scrolled{vertical ? 0 : -req.viewDelta,
                                                                   vertical ? -req.viewDelta : 0};
                        if (!isAnimated || shown == WorkspaceStreamMode::Overview) {
                            m_motionRuntime->applyStripImmediateDelta(strip, static_cast<double>(req.viewDelta),
                                                                      vertical, workArea, part);
                        } else {
                            (void)m_motionRuntime->applyStripBatchDelta(strip, static_cast<double>(req.viewDelta),
                                                                        vertical, workArea, part);
                        }
                        // The overview keeps its windows in place too. A strip that is back where it started stands
                        // still at once, and its windows are not there yet all the same.
                        if (isAnimated) {
                            m_compositor->scrollStrip(strip, scrolled[0], scrolled[1]);
                        }
                    }
                }
                if (!targets.empty()) {
                    recordEngineMoveTargets(targets);
                    (void)m_compositor->beginLayoutTransaction(targets);
                }
                // Each call can give the strip a new layout, so this comes after the present one.
                for (const ViewId vid : notHeardByStrip) {
                    (void)giveMaximizeToStrip(vid);
                    if (!self || !m_running || !m_compositor) {
                        return;
                    }
                }
                for (const auto& fl : plan.floats) {
                    if (fl.windowId.isValid()) {
                        evaluateWindowRules(PhosphorHost::toViewId(fl.windowId), /*isInitialOpen=*/false);
                    }
                }
                for (const auto& tile : plan.tiles) {
                    if (tile.windowId.isValid()) {
                        evaluateWindowRules(PhosphorHost::toViewId(tile.windowId),
                                            /*isInitialOpen=*/false);
                    }
                }
            });

        QObject::connect(tiling, &PhosphorEngineRuntime::TilingService::windowsUntiledOnScreen, this,
                         [this](const QString& screenId, const QStringList& windowIds) {
                             if (m_tilingHandler) {
                                 (void)m_tilingHandler->applyUntiledWindows(screenId, windowIds);
                                 syncTiledStates();
                             }
                             for (const QString& wid : windowIds) {
                                 if (const ViewId vid = resolveViewByWindowId(wid); vid.isValid()) {
                                     evaluateWindowRules(vid, /*isInitialOpen=*/false);
                                 }
                             }
                         });

        QObject::connect(
            tiling, &PhosphorEngineRuntime::TilingService::focusWindowRequested, this, [this](const QString& windowId) {
                if (!m_tilingHandler || !m_compositor) {
                    return;
                }
                const ViewId vid = resolveViewByWindowId(windowId);
                const ViewId shown = m_compositor->shownTabFor(vid);
                const bool focused =
                    m_tilingHandler->handleFocusWindowRequested(shown == vid ? windowId : canonicalIdForView(shown))
                        .isValid();
                // The handler takes only a window that shows. A step past the last tile names one on the
                // next workspace.
                if (!focused && shown.isValid() && !m_compositor->isSessionLocked()) {
                    (void)m_compositor->showAndFocusView(shown);
                }
            });

        QObject::connect(tiling, &PhosphorEngineRuntime::TilingService::windowFloatingChanged, this,
                         [this](const QString& windowId, bool isFloating, const QString& /*screenId*/) {
                             if (isFloating && m_tilingHandler) {
                                 m_tilingHandler->clearWindowTiledAllScreens(windowId);
                                 syncTiledStates();
                             }
                             const ViewId vid = resolveViewByWindowId(windowId);
                             if (m_compositor && vid.isValid()) {
                                 applyEngineFloatingState(vid, isFloating);
                             }
                         });

        QObject::connect(
            tiling, &PhosphorEngineRuntime::TilingService::managedScreensChanged, this,
            [this](const QStringList& screenIds, bool isDesktopSwitch, const QVariantMap& /*screenDesktops*/) {
                if (!m_tilingHandler) {
                    return;
                }
                m_layoutModes.clear();
                const QSet<QString> nextScreens(screenIds.cbegin(), screenIds.cend());
                const QSet<QString> prevScreens = m_tilingHandler->managedScreens();
                if (!isDesktopSwitch) {
                    for (const QString& screen : prevScreens) {
                        if (!nextScreens.contains(screen)) {
                            const QSet<QString> tiled = m_tilingHandler->tiledWindowsOnScreen(screen);
                            if (!tiled.isEmpty()) {
                                (void)m_tilingHandler->applyUntiledWindows(screen,
                                                                           QStringList(tiled.cbegin(), tiled.cend()));
                                syncTiledStates();
                            }
                        }
                    }
                }
                QSet<QString> addedScreens;
                for (const QString& screen : nextScreens) {
                    if (!prevScreens.contains(screen)) {
                        addedScreens.insert(screen);
                    }
                }
                m_tilingHandler->setManagedScreens(screenIds);
                syncTiledStates();
                cancelActiveTouchpadGesture();
                reevaluateAllWindowRules();
                if (isDesktopSwitch) {
                    announceOpenWindows(nextScreens);
                } else if (!addedScreens.isEmpty()) {
                    announceOpenWindows(addedScreens);
                }
                if (!isDesktopSwitch) {
                    queueRefusedFloatsInView();
                }
                Q_EMIT runningLayoutModesChanged();
            });
    }

    if (auto* scrolling = m_runtime->scrollingService()) {
        QObject::connect(
            scrolling, &PhosphorEngineRuntime::ScrollingService::scrollingScreensChanged, this,
            [this](const QStringList& screenIds, bool isContextSwitch, const QStringList& leavingToAutotile) {
                // A screen that goes from tiling to scrolling, or back, stays in the managed set, so
                // managedScreensChanged does not announce its windows. The engine that takes the screen over
                // starts empty and places nothing until each window is announced to it.
                m_layoutModes.clear();
                QSet<QString> flipped;
                if (m_tilingHandler) {
                    if (!isContextSwitch) {
                        const QSet<QString> before = m_tilingHandler->scrollingScreens();
                        for (const QString& screen : screenIds) {
                            if (!before.contains(screen) && m_tilingHandler->isManagedScreen(screen)) {
                                flipped.insert(screen);
                            }
                        }
                        for (const QString& screen : leavingToAutotile) {
                            if (m_tilingHandler->isManagedScreen(screen)) {
                                flipped.insert(screen);
                            }
                        }
                    }
                    m_tilingHandler->setScrollingScreens(screenIds);
                    for (const QString& screen : std::as_const(flipped)) {
                        // The tiles belong to the engine that let the screen go.
                        const QSet<QString> tiled = m_tilingHandler->tiledWindowsOnScreen(screen);
                        (void)m_tilingHandler->applyUntiledWindows(screen, QStringList(tiled.cbegin(), tiled.cend()));
                    }
                }
                cancelActiveTouchpadGesture();
                reevaluateAllWindowRules();
                if (isContextSwitch) {
                    // The mode of a hidden workspace can change. Its windows open in the new engine now.
                    flipped = QSet<QString>(screenIds.cbegin(), screenIds.cend());
                    flipped.unite(QSet<QString>(leavingToAutotile.cbegin(), leavingToAutotile.cend()));
                }
                if (!flipped.isEmpty()) {
                    announceOpenWindows(flipped);
                    syncTiledStates();
                }
                if (!isContextSwitch) {
                    queueRefusedFloatsInView();
                }
                Q_EMIT runningLayoutModesChanged();
            });
        QObject::connect(scrolling, &PhosphorEngineRuntime::ScrollingService::scrollEffectBehaviourChanged, this,
                         [this](const QVariantMap& /*behaviour*/) {
                             m_stripCrops.reset();
                             m_compositor->damageAllOutputs();
                             if (m_gesturePhase != GesturePhase::Idle
                                 && m_gestureMode == PhosphorEngine::TouchpadGestures::PlacementMode::Scroll
                                 && scrollAxisVerticalForScreen(m_gestureScreenId) != m_gestureStripVertical) {
                                 cancelActiveTouchpadGesture();
                             }
                         });
    }

    if (auto* wt = m_runtime->windowTracker()) {
        if (auto* const snap = wt->snapEngine()) {
            QObject::connect(
                snap, &PhosphorSnapEngine::SnapEngine::snappedByUser, this,
                [this](const QString& windowId, const PhosphorEngine::PlacementStateKey& key) {
                    if (m_applyingSettleVerdicts) {
                        return;
                    }
                    const ViewId vid = resolveViewByWindowId(windowId);
                    if (!vid.isValid()) {
                        return;
                    }
                    const ViewId holder = tileHolderFor(vid);
                    if (m_floatTogglePendingMoveHolder.isValid() && holder == m_floatTogglePendingMoveHolder) {
                        if (const auto pendingIt = m_pendingOutputMoves.constFind(holder.raw);
                            pendingIt != m_pendingOutputMoves.cend()) {
                            const bool matchesOld = key.screenId.isEmpty()
                                || (!pendingIt->preMoveScreen.isEmpty()
                                    && PhosphorIdentity::VirtualScreenId::samePhysical(key.screenId,
                                                                                       pendingIt->preMoveScreen))
                                || (!pendingIt->preMoveEngineScreen.isEmpty()
                                    && PhosphorIdentity::VirtualScreenId::samePhysical(key.screenId,
                                                                                       pendingIt->preMoveEngineScreen));
                            if (matchesOld) {
                                return;
                            }
                        }
                    }
                    cancelPendingOutputMove(vid, /*markTouched=*/true,
                                            /*deferCrossingFromPreMove=*/false,
                                            /*clearDeferred=*/true);
                });
        }
        QObject::connect(
            wt, &PhosphorEngineRuntime::WindowTracker::applyGeometriesBatch, this,
            [this](PhosphorProtocol::WindowGeometryList geometries, const QString& action) {
                if (action == QLatin1String("vs_reconfigure")) {
                    // The engine lays out the new parts before handleSplitChanged() turns them off too.
                    geometries.removeIf([this](const auto& entry) {
                        const ViewHot* const vh = m_compositor->views().hot(resolveViewByWindowId(entry.windowId));
                        return vh
                            && m_compositor->workspaceLayoutMode(
                                   vh->sticky ? m_compositor->activeWorkspaceForOutput(vh->output) : vh->workspace)
                            == WorkspaceLayoutMode::Off;
                    });
                }
                applyWindowGeometries(geometries,
                                      action == QLatin1String("restate") ? FrameCause::Restate : FrameCause::Place);
            });

        QObject::connect(wt, &PhosphorEngineRuntime::WindowTracker::updatedWindowGeometriesReady, this,
                         [this](const PhosphorProtocol::WindowGeometryList& geometries) {
                             applyWindowGeometries(geometries, FrameCause::Reapply);
                         });

        QObject::connect(
            wt, &PhosphorEngineRuntime::WindowTracker::applyGeometryRequested, this,
            [this](const QString& windowId, int x, int y, int width, int height, const QString& zoneId,
                   const QString& screenId, bool sizeOnly, int purpose) {
                if (!m_compositor || width <= 0 || height <= 0) {
                    return;
                }
                const ViewId vid = resolveViewByWindowId(windowId);
                if (!vid.isValid()) {
                    return;
                }
                if (m_askedPlace && m_askedPlace->view == vid) {
                    m_askedPlace->frame = RectI{x, y, width, height};
                    m_askedPlace->output = outputIdForScreenId(screenId);
                    m_askedPlace->isZone = !zoneId.isEmpty();
                    m_askedPlace->isSizeOnly = sizeOnly;
                    return;
                }
                // When a window opens, the engine says that it floats after it gives the geometry. The content has to
                // fit the border of a free window, or the frame loses the difference of the two borders.
                const auto takeFloat = [this, vid, &windowId]() {
                    const QScopedValueRollback<ViewId> guard(m_placedFloat, m_compositor->shownTabFor(vid));
                    if (isViewManagedByPlacement(vid) && m_runtime->windowTracker()->isWindowFloating(windowId)) {
                        applyEngineFloatingState(vid, /*isFloating=*/true);
                    }
                };
                if (sizeOnly) {
                    takeFloat();
                    // The engine sends 0,0 here. Only the size has a meaning.
                    restoreFreeSize(vid, width, height);
                    return;
                }
                // The engine names a tab group by its first tab, and the tab that shows gets the frame of a float.
                const ViewId shown = m_compositor->shownTabFor(vid);
                const ViewHot* const shownHot = m_compositor->views().hot(shown);
                if (zoneId.isEmpty()
                    && ((m_placedFloat.isValid() && m_placedFloat == shown)
                        || (shownHot && shownHot->interactiveMoving))) {
                    takeFloat();
                    updateZoneFrame(vid, RectI{});
                    return; // The user put the window where it is, for example with a drop, or holds it now.
                }
                const ViewId floatHolder = tileHolderFor(vid);
                const bool isFloatToggleForPending =
                    m_floatTogglePendingMoveHolder.isValid() && floatHolder == m_floatTogglePendingMoveHolder;
                if (isFloatToggleForPending && !zoneId.isEmpty()) {
                    if (const auto pendingIt = m_pendingOutputMoves.constFind(floatHolder.raw);
                        pendingIt != m_pendingOutputMoves.cend()) {
                        const bool matchesOld = screenId.isEmpty()
                            || (!pendingIt->preMoveScreen.isEmpty()
                                && PhosphorIdentity::VirtualScreenId::samePhysical(screenId, pendingIt->preMoveScreen))
                            || (!pendingIt->preMoveEngineScreen.isEmpty()
                                && PhosphorIdentity::VirtualScreenId::samePhysical(screenId,
                                                                                   pendingIt->preMoveEngineScreen));
                        if (matchesOld) {
                            return;
                        }
                    }
                }
                const RectI frame{x, y, width, height};
                // Without a zone, the engine can move a window with its live size, which is the area of a
                // maximized one. It limits that size to the area of the output.
                const RectI live = m_compositor->viewFrameGeometry(shown);
                const OutputHot* const output = m_compositor->outputs().hot(outputIdForScreenId(screenIdAtRect(frame)));
                const RectI area = output ? output->workArea() : live;
                const bool isLiveSize = (width == live.width || width == std::min(live.width, area.width))
                    && (height == live.height || height == std::min(live.height, area.height));
                const RectI place = !zoneId.isEmpty() || !isLiveSize ? frame : RectI{};
                if (zoneId.isEmpty()) {
                    takeFloat();
                }
                updateZoneFrame(vid, place);
                const bool isRestated = purpose == static_cast<int>(PhosphorProtocol::PlacementPurpose::Restatement);
                if (zoneId.isEmpty()) {
                    if (const auto pendingIt = m_pendingOutputMoves.constFind(floatHolder.raw);
                        pendingIt != m_pendingOutputMoves.cend()) {
                        const bool matchesPreMove = !screenId.isEmpty() && !pendingIt->preMoveScreen.isEmpty()
                            && PhosphorIdentity::VirtualScreenId::samePhysical(screenId, pendingIt->preMoveScreen);
                        const bool matchesPreEngine = !screenId.isEmpty() && !pendingIt->preMoveEngineScreen.isEmpty()
                            && PhosphorIdentity::VirtualScreenId::samePhysical(screenId,
                                                                               pendingIt->preMoveEngineScreen);
                        if (isFloatToggleForPending && (screenId.isEmpty() || matchesPreMove || matchesPreEngine)) {
                            return;
                        }
                        if (!m_applyingSettleVerdicts && m_openingView != vid) {
                            if (matchesPreMove || matchesPreEngine) {
                                return;
                            }
                            if (!isFloatToggleForPending && !isRestated && !screenId.isEmpty()) {
                                cancelPendingOutputMove(vid, /*markTouched=*/true, /*deferCrossingFromPreMove=*/false,
                                                        /*clearDeferred=*/true);
                            }
                        }
                    }
                    const RectI free = m_compositor->frameToContentGeometry(shown, frame);
                    moveFloat({shown, fitToClientLimits(shown, free), /*resizing=*/false, place,
                               outputIdForScreenId(screenId)});
                    return;
                }
                const OutputId named = outputIdForScreenId(screenId);
                if (!isRestated && !m_applyingSettleVerdicts && m_openingView != vid) {
                    cancelPendingOutputMove(vid, /*markTouched=*/true, /*deferCrossingFromPreMove=*/false,
                                            /*clearDeferred=*/true);
                }
                const RectI shownFrame = isRestated ? restatedFrame(shown, frame, named) : frame;
                const RectI content = m_compositor->frameToContentGeometry(vid, shownFrame);
                const LayoutTransactionTarget target{vid, content, /*resizing=*/false, place, named};
                recordEngineMoveTargets({target});
                (void)m_compositor->beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1));
            });

        // The user chose a window in Snap Assist. The engine only asks for the
        // move, and the compositor makes the snap, as it does after a drag.
        QObject::connect(wt, &PhosphorEngineRuntime::WindowTracker::moveSpecificWindowToZoneRequested, this,
                         [this](const QString& windowId, const QString& zoneId, int x, int y, int width, int height) {
                             snapChosenWindow(windowId, zoneId, QRect(x, y, width, height));
                         });

        QObject::connect(wt, &PhosphorEngineRuntime::WindowTracker::activateWindowRequested, this,
                         [this](const QString& windowId) {
                             const ViewId named = resolveViewByWindowId(windowId);
                             const ViewId vid = m_compositor ? m_compositor->shownTabFor(named) : named;
                             if (!m_compositor || !vid.isValid()) {
                                 return;
                             }
                             // The user can choose a window that is minimized or on another workspace. Nothing changes
                             // the workspace or shows a window behind the lock screen.
                             if (!m_compositor->isSessionLocked()) {
                                 (void)m_compositor->showAndFocusView(vid);
                             } else if (m_compositor->isViewVisibleOnActiveWorkspace(vid)) {
                                 m_compositor->raiseView(vid);
                                 m_compositor->focusView(vid);
                             }
                         });

        QObject::connect(wt, &PhosphorEngineRuntime::WindowTracker::raiseWindowsRequested, this,
                         [this](const QStringList& windowIds) {
                             if (!m_compositor) {
                                 return;
                             }
                             for (const QString& wid : windowIds) {
                                 const ViewId vid = m_compositor->shownTabFor(resolveViewByWindowId(wid));
                                 if (vid.isValid()) {
                                     m_compositor->raiseView(vid);
                                 }
                             }
                         });

        // Every desktop or output move of the engine. The connection is direct,
        // so the number is read in the numbering the engine decided in, before
        // any workspace can be removed. The desktop id names the engine's
        // desktop and is not a workspace id of this compositor. Output-only
        // moves (desktop below 1 with a targetScreenId) relocate the view onto
        // the target output; combined moves apply the output leg before the
        // workspace leg so per-output workspace reconciliation does not
        // overwrite the requested workspace.
        QObject::connect(
            wt, &PhosphorEngineRuntime::WindowTracker::windowWorkspaceMoveRequested, this,
            [this](const QString& windowId, const QString& /*desktopId*/, int desktop, const QString& targetScreenId) {
                if (!m_compositor || (desktop <= 0 && targetScreenId.isEmpty())) {
                    return;
                }
                const ViewId vid = m_compositor->shownTabFor(resolveViewByWindowId(windowId));
                if (!vid.isValid() || (m_openingView == vid && isDialogOrChild(vid))) {
                    return; // The rules do not take a dialog away from its parent.
                }
                const QScopedValueRollback<bool> suppressGuard(m_suppressUserOrderTracking,
                                                               m_suppressUserOrderTracking || m_openingView == vid);
                WorkspaceId ws;
                if (desktop > 0) {
                    ws = m_compositor->workspaceAtPosition(static_cast<std::uint32_t>(desktop));
                    if (!ws.isValid()) {
                        ws = m_compositor->workspaceByNumber(static_cast<std::uint32_t>(desktop));
                    }
                }
                if (!targetScreenId.isEmpty()) {
                    const OutputId targetOutput = outputIdForScreenId(targetScreenId);
                    const ViewHot* const vh = m_compositor->views().hot(vid);
                    if (targetOutput.isValid() && vh && vh->output != targetOutput) {
                        bool insertedPending = false;
                        if (ws.isValid()) {
                            // Combined output+workspace move: suppress intermediate
                            // screen-crossing announcement on the old workspace;
                            // the workspace move below places the view on ws.
                            const OutputCold* const oc = m_compositor->outputs().cold(targetOutput);
                            if (oc) {
                                m_pendingEngineScreen.insert(
                                    vid.raw, PhosphorScreens::ScreenIdentity::idForName(utf8ToQString(oc->name)));
                                insertedPending = true;
                            }
                        }
                        (void)m_compositor->moveViewToOutput(vid, targetOutput);
                        if (insertedPending) {
                            // setViewGeometry dispatches onViewGeometryChanged synchronously;
                            // clear any leftover mark if moveViewToOutput failed or geometry
                            // was unchanged so a future user crossing is never suppressed.
                            m_pendingEngineScreen.remove(vid.raw);
                        }
                    }
                }
                if (ws.isValid()) {
                    (void)m_compositor->moveViewToWorkspace(vid, ws);
                }
            });

        // The engine has workspaces with names only where it manages them. Here the compositor does.
        wt->setWorkspaceRouteResolver([this](const QString& entryId, const QString& name, const QString& windowId,
                                             bool /*moveOutput*/, QString* ownerScreen) {
            const PhosphorRules::RuleAction route{
                QString(PhosphorEngineRules::ActionType::RouteToWorkspace),
                {{QString(PhosphorEngineRules::ActionParam::TargetWorkspaceId), entryId},
                 {QString(PhosphorEngineRules::ActionParam::TargetWorkspaceName), name}}};
            return routeToWorkspace(windowId, route, ownerScreen);
        });

        QObject::connect(wt, &PhosphorEngineRuntime::WindowTracker::windowFloatingChanged, this,
                         [this, wt](const QString& windowId, bool isFloating, const QString& /*screenId*/) {
                             if (m_askedPlace && m_askedPlace->view == resolveViewByWindowId(windowId)) {
                                 using PhosphorEngine::WindowPlacement;
                                 // The engine saves the float after this message. Now the window has only the record
                                 // of the window before it.
                                 const auto record = wt->service()->placementStore().peekExact(windowId);
                                 m_askedPlace->isFloating = isFloating;
                                 m_askedPlace->hasRecordOfFloat = record
                                     && record->slotFor(WindowPlacement::snapEngineId()).state
                                         == WindowPlacement::stateFloating();
                                 if (isFloating && !m_askedPlace->hasRecordOfFloat) {
                                     // Before this message, the engine gives a frame of an earlier window. A window
                                     // that the user did not float has the size that its client chooses. The output
                                     // of a rule comes after the message.
                                     m_askedPlace->frame = {};
                                     m_askedPlace->isSizeOnly = false;
                                     m_askedPlace->hasOwnSize = true;
                                 }
                                 return;
                             }
                             if (isFloating && m_tilingHandler) {
                                 m_tilingHandler->clearWindowTiledAllScreens(windowId);
                                 syncTiledStates();
                             }
                             const ViewId vid = resolveViewByWindowId(windowId);
                             if (m_compositor && vid.isValid()) {
                                 applyEngineFloatingState(vid, isFloating);
                             }
                         });

        QObject::connect(wt, &PhosphorEngineRuntime::WindowTracker::parkReseated, this,
                         [this, wt](const QString& windowId, const QString& /*outputUuid*/) {
                             // The window floated while its output was away. The engine has it in its place again,
                             // and says nothing more about the float.
                             const ViewId vid = resolveViewByWindowId(windowId);
                             if (vid.isValid()) {
                                 applyEngineFloatingState(vid, wt->isWindowFloating(windowId));
                             }
                         });

        QObject::connect(wt, &PhosphorEngineRuntime::WindowTracker::parkDropped, this,
                         [this](const QString& windowId, const QString& outputUuid) {
                             if (m_screenChangeHandler) {
                                 m_screenChangeHandler->noteParkDropped(windowId, outputUuid);
                             }
                         });
    }

    if (auto* settings = m_runtime->settings()) {
        QObject::connect(settings, &PhosphorEngineRuntime::Settings::snapAssistEnabledChanged, this, [this]() {
            if (m_snapAssistHandler && m_runtime && m_runtime->settings()) {
                m_snapAssistHandler->setEnabled(m_runtime->settings()->snapAssistEnabled());
            }
        });
        QObject::connect(settings, &PhosphorEngineRuntime::Settings::animationsEnabledChanged, this,
                         &PlacementController::applyAnimationSetting);
        QObject::connect(settings, &PhosphorEngineRuntime::Settings::shaderProfileTreeChanged, this, [this]() {
            syncShaderAndMotionTreesFromSettings();
        });
        QObject::connect(settings, &PhosphorEngineRuntime::Settings::motionProfileTreeChanged, this, [this]() {
            syncShaderAndMotionTreesFromSettings();
        });
        QObject::connect(settings, &PhosphorEngineRuntime::Settings::animationProfileChanged, this, [this]() {
            syncShaderAndMotionTreesFromSettings();
        });
        QObject::connect(settings, &PhosphorEngineRuntime::Settings::decorationProfileTreeChanged, this, [this]() {
            syncDecorationTreeFromSettings();
        });
        QObject::connect(settings, &PhosphorEngineRuntime::Settings::decorationAnimateFocusedOnlyChanged, this,
                         [this]() {
                             syncDecorationPolicyFromSettings();
                         });
        QObject::connect(settings, &PhosphorEngineRuntime::Settings::decorationPauseWhenIdleChanged, this, [this]() {
            syncDecorationPolicyFromSettings();
        });
        QObject::connect(settings, &PhosphorEngineRuntime::Settings::decorationIdleTimeoutSecChanged, this, [this]() {
            syncDecorationPolicyFromSettings();
        });
        QObject::connect(settings, &PhosphorEngineRuntime::Settings::decorationBlurScaleMultiplierChanged, this,
                         [this]() {
                             syncDecorationPolicyFromSettings();
                         });
        QObject::connect(settings, &PhosphorEngineRuntime::Settings::decorationSuppressWhileFullscreenChanged, this,
                         [this]() {
                             syncDecorationPolicyFromSettings();
                         });
        QObject::connect(settings, &PhosphorEngineRuntime::Settings::scrollingTabIndicatorEnabledChanged, this,
                         [this]() {
                             syncTabIndicatorConfigFromSettings();
                         });
        QObject::connect(settings, &PhosphorEngineRuntime::Settings::scrollingTabIndicatorStyleChanged, this, [this]() {
            syncTabIndicatorConfigFromSettings();
        });
        QObject::connect(settings, &PhosphorEngineRuntime::Settings::scrollingTabIndicatorPositionChanged, this,
                         [this]() {
                             syncTabIndicatorConfigFromSettings();
                         });
        QObject::connect(settings, &PhosphorEngineRuntime::Settings::scrollingTabIndicatorLengthProportionChanged, this,
                         [this]() {
                             syncTabIndicatorConfigFromSettings();
                         });
        QObject::connect(settings, &PhosphorEngineRuntime::Settings::scrollingTabIndicatorGapsBetweenTabsChanged, this,
                         [this]() {
                             syncTabIndicatorConfigFromSettings();
                         });
        QObject::connect(settings, &PhosphorEngineRuntime::Settings::scrollingTabIndicatorGapChanged, this, [this]() {
            syncTabIndicatorConfigFromSettings();
        });
        QObject::connect(settings, &PhosphorEngineRuntime::Settings::scrollingTabIndicatorWidthChanged, this, [this]() {
            syncTabIndicatorConfigFromSettings();
        });
        QObject::connect(settings, &PhosphorEngineRuntime::Settings::scrollingTabIndicatorCornerRadiusChanged, this,
                         [this]() {
                             syncTabIndicatorConfigFromSettings();
                         });
        QObject::connect(settings, &PhosphorEngineRuntime::Settings::snappingKeepFloatingAboveChanged, this, [this]() {
            reevaluateAllWindowRules();
        });
        QObject::connect(settings, &PhosphorEngineRuntime::Settings::autotileKeepFloatingAboveChanged, this, [this]() {
            reevaluateAllWindowRules();
        });
        QObject::connect(settings, &PhosphorEngineRuntime::Settings::scrollingKeepFloatingAboveChanged, this, [this]() {
            reevaluateAllWindowRules();
        });
        QObject::connect(settings, &PhosphorEngineRuntime::Settings::systemColorSchemeChanged, this,
                         &PlacementController::reevaluateAllWindowRules);
        QObject::connect(settings, &PhosphorEngineRuntime::Settings::disabledDesktopsChanged, this,
                         &PlacementController::runningLayoutModesChanged);
        QObject::connect(settings, &PhosphorEngineRuntime::Settings::disabledMonitorsChanged, this,
                         &PlacementController::runningLayoutModesChanged);
        // The engines report only the screens in view.
        QObject::connect(settings, &PhosphorEngineRuntime::Settings::autotileEnabledChanged, this,
                         &PlacementController::runningLayoutModesChanged);
        QObject::connect(settings, &PhosphorEngineRuntime::Settings::scrollingEnabledChanged, this,
                         &PlacementController::runningLayoutModesChanged);
        QObject::connect(settings, &PhosphorEngineRuntime::Settings::defaultAutotileAlgorithmChanged, this,
                         &PlacementController::runningLayoutModesChanged);
        QObject::connect(settings, &PhosphorEngineRuntime::Settings::suppressDefaultLayoutAssignmentChanged, this,
                         &PlacementController::runningLayoutModesChanged);
        QObject::connect(settings, &PhosphorEngineRuntime::Settings::snappingEnabledChanged, this, [this]() {
            if (m_runtime && m_runtime->settings() && !m_runtime->settings()->snappingEnabled()
                && m_gestureMode == PhosphorEngine::TouchpadGestures::PlacementMode::Snap) {
                cancelActiveTouchpadGesture();
            }
            Q_EMIT runningLayoutModesChanged();
        });
        QObject::connect(settings, &PhosphorEngineRuntime::Settings::gesturesEnabledChanged, this, [this]() {
            syncGestureConfigFromSettings();
        });
        QObject::connect(settings, &PhosphorEngineRuntime::Settings::gesturesNaturalScrollChanged, this, [this]() {
            syncGestureConfigFromSettings();
        });
        QObject::connect(settings, &PhosphorEngineRuntime::Settings::gesturesSwipeThresholdChanged, this, [this]() {
            syncGestureConfigFromSettings();
        });
        QObject::connect(settings, &PhosphorEngineRuntime::Settings::gesturesPinchThresholdChanged, this, [this]() {
            syncGestureConfigFromSettings();
        });
        QObject::connect(settings, &PhosphorEngineRuntime::Settings::gesturesAxisLockDeadzoneChanged, this, [this]() {
            syncGestureConfigFromSettings();
        });
        QObject::connect(settings, &PhosphorEngineRuntime::Settings::gesturesPanSensitivityChanged, this, [this]() {
            syncGestureConfigFromSettings();
        });
        QObject::connect(settings, &PhosphorEngineRuntime::Settings::gesturesBindingsChanged, this, [this]() {
            syncGestureConfigFromSettings();
        });
    }

    if (auto* rules = m_runtime->ruleService()) {
        QObject::connect(rules, &PhosphorEngineRuntime::RuleService::rulesChanged, this, [this](bool /*persisted*/) {
            reloadWindowRules();
            m_moveStart.missedTile = true;
            // A rule can turn an engine off on a screen.
            Q_EMIT runningLayoutModesChanged();
            // The engine reads the rules one event later, and only then it queues its message about the screens.
            QMetaObject::invokeMethod(this, &PlacementController::queueZoneFrames, Qt::QueuedConnection);
        });
    }

    if (auto* shaders = m_runtime->shaderService()) {
        QObject::connect(shaders, &PhosphorEngineRuntime::ShaderService::shadersChanged, this, [this]() {
            syncFacetSettingsToEffects();
        });
    }

    if (auto* wt = m_runtime->windowTracker()) {
        QObject::connect(wt, &PhosphorEngineRuntime::WindowTracker::windowZoneChanged, this,
                         [this](const QString& windowId, const QString& /*zoneId*/) {
                             queueZoneFrames();
                             if (const ViewId vid = resolveViewByWindowId(windowId); vid.isValid()) {
                                 endFloatInZone(vid);
                                 evaluateWindowRules(vid, /*isInitialOpen=*/false);
                             }
                         });
        // A window on every workspace can have a zone on one of them only. The engine reports that change here.
        QObject::connect(wt, &PhosphorEngineRuntime::WindowTracker::windowStateChanged, this,
                         &PlacementController::queueZoneFrames);
    }

    if (auto* drag = m_runtime->dragResolver()) {
        QObject::connect(drag, &PhosphorEngineRuntime::DragResolver::snapAssistReady, this,
                         [this](const QString& windowId, const QString& releaseScreenId,
                                const PhosphorProtocol::EmptyZoneList& emptyZones) {
                             if (m_snapAssistHandler) {
                                 m_snapAssistHandler->asyncShow(windowId, releaseScreenId, emptyZones);
                             }
                         });
    }
}

static bool isTilingMode(WorkspaceLayoutMode mode)
{
    return mode != WorkspaceLayoutMode::Snap && mode != WorkspaceLayoutMode::Default
        && mode != WorkspaceLayoutMode::Off;
}

/// Whether one engine runs both modes. Then they share the state of a window.
static bool haveSameEngine(WorkspaceLayoutMode first, WorkspaceLayoutMode second)
{
    return first == second
        || (isTilingMode(first) && isTilingMode(second) && first != WorkspaceLayoutMode::Scroll
            && second != WorkspaceLayoutMode::Scroll);
}

void PlacementController::syncInitialOutputsAndViews()
{
    if (!m_compositor || !m_runtime) {
        return;
    }
    if (auto* sm = m_runtime->screenManager()) {
        for (const OutputId oid : m_compositor->outputs().ids()) {
            const OutputHot* const oh = m_compositor->outputs().hot(oid);
            const OutputCold* const oc = m_compositor->outputs().cold(oid);
            if (!oh || !oc || !oh->enabled) {
                continue;
            }
            const QString name = utf8ToQString(oc->name);
            const RectI workRect = oh->workArea();
            const QRect avail(workRect.x, workRect.y, workRect.width, workRect.height);
            sm->setCompositorAvailableGeometry(name, avail);
            reportPixelSize(*oh, *oc);
        }
    }
    for (const ViewId vid : m_compositor->views().ids()) {
        if (const ViewHot* const vh = m_compositor->views().hot(vid); vh && vh->mapped) {
            m_liveViews.insert(vid.raw);
            m_reportedMinSizes.insert(vid.raw, effectiveMinSizeForView(vid));
            if (vh->floating) {
                m_floatingViews.insert(vid.raw);
            }
            if (const QString sid = screenIdForView(vid); !sid.isEmpty()) {
                m_viewLastScreen.insert(vid.raw, sid);
            }
            if (m_compositor->isViewFullscreen(vid)) {
                m_fullscreenViews.insert(vid.raw);
            }
            if (vh->minimized) {
                m_minimizedViews.insert(vid.raw);
            }
            if (m_compositor->isViewMaximized(vid)) {
                m_maximizedViews.insert(vid.raw);
            }
            publishViewMetadata(vid);
            // The file is of the last session. This window was open before the controller stopped.
            m_recordsOfLastSession.remove(canonicalIdForView(vid));
            reportFloat(vid);
            // The user can have made this float while no engine ran.
            holdUnknownFloat(vid);
            evaluateWindowRules(vid, /*isInitialOpen=*/false);
        }
    }
    m_lastFocusedView = m_compositor->activeView();
    forgetClosedWindows();
}

void PlacementController::initEffectsRuntime()
{
    if (!m_options.enableEffectsRuntime || !m_compositor || !m_options.renderer) {
        return;
    }

    const bool includeSystem = m_options.discoverSystemEffectPacks;
    m_motionRuntime = std::make_unique<MotionRuntime>();
    const QStringList curveDirs = discoverDataSubdirs(PhosphorPaths::commonDataSubdir(QStringLiteral("curves")),
                                                      m_options.extraCurvePaths, includeSystem);
    for (const QString& dir : curveDirs) {
        (void)m_motionRuntime->loadCurvesFromDirectory(dir, PhosphorAnimation::LiveReload::Off);
    }
    m_motionRuntime->attachCompositor(*m_compositor);

    m_animationController = std::make_unique<AnimationPackController>();
    const QStringList animDirs =
        discoverDataSubdirs(PhosphorPaths::commonDataSubdir(QStringLiteral("shaders/animations")),
                            m_options.extraAnimationPackPaths, includeSystem);
    if (!animDirs.isEmpty()) {
        m_animationController->addPackSearchPaths(animDirs, PhosphorFsLoader::LiveReload::Off);
    }
    m_animationController->attach(*m_compositor, *m_options.renderer, *m_motionRuntime);

    m_surfaceController = std::make_unique<SurfaceDecorationController>();
    const QStringList surfDirs = discoverDataSubdirs(PhosphorPaths::commonDataSubdir(QStringLiteral("shaders/surface")),
                                                     m_options.extraSurfacePackPaths, includeSystem);
    if (!surfDirs.isEmpty()) {
        m_surfaceController->addPackSearchPaths(surfDirs, PhosphorFsLoader::LiveReload::Off);
    }
    m_surfaceController->attach(*m_compositor, *m_options.renderer);

    m_pointerController = std::make_unique<PointerTrailController>();
    const QStringList ptrDirs = discoverDataSubdirs(PhosphorPaths::commonDataSubdir(QStringLiteral("shaders/pointer")),
                                                    m_options.extraPointerPackPaths, includeSystem);
    if (!ptrDirs.isEmpty()) {
        m_pointerController->addPackSearchPaths(ptrDirs, PhosphorFsLoader::LiveReload::Off);
    }
    m_pointerController->attach(*m_compositor, *m_options.renderer);

    // Only a later change of the packs is a reload.
    QObject::connect(&m_animationController->registry(),
                     &PhosphorAnimationShaders::AnimationShaderRegistry::effectsChanged, this,
                     &PlacementController::effectsReloaded);
    QObject::connect(&m_surfaceController->registry(), &PhosphorSurfaceShaders::SurfaceShaderRegistry::effectsChanged,
                     this, &PlacementController::effectsReloaded);
    QObject::connect(&m_pointerController->registry(), &PhosphorPointerShaders::PointerShaderRegistry::effectsChanged,
                     this, &PlacementController::effectsReloaded);
}

void PlacementController::shutdownEffectsRuntime()
{
    if (m_pointerController) {
        m_pointerController->detach();
        m_pointerController.reset();
    }
    if (m_surfaceController) {
        m_surfaceController->detach();
        m_surfaceController.reset();
    }
    if (m_animationController) {
        m_animationController->detach();
        m_animationController.reset();
    }
    if (m_motionRuntime) {
        if (m_compositor) {
            m_motionRuntime->detachCompositor(*m_compositor);
        }
        m_motionRuntime.reset();
    }
}

void PlacementController::syncShaderAndMotionTreesFromSettings()
{
    if (!m_runtime || !m_runtime->settings() || !m_motionRuntime) {
        return;
    }
    auto* settings = m_runtime->settings();
    m_motionRuntime->shaderProfileTree() = settings->shaderProfileTree();
    m_motionRuntime->loadMotionProfileTreeFromVariantMap(settings->motionProfileTree());
    const PhosphorAnimation::Profile globalProfile = settings->animationProfile();
    PhosphorAnimation::Profile mergedBaseline = m_motionRuntime->profileTree().baseline();
    // The defaults of the engine are not a choice of the user. Without one, a movement uses the spring of the design
    // language, and a fade uses the times of the effects section.
    using Defaults = PhosphorEngineRuntime::ConfigDefaults;
    const auto defaultCurve = Defaults::fallbackCurveRegistry().tryCreate(Defaults::animationEasingCurve());
    const bool curveChosen =
        mergedBaseline.curve || (globalProfile.curve && !(defaultCurve && globalProfile.curve->equals(*defaultCurve)));
    // A spring has no duration, so a duration that the user sets keeps the curve with a time.
    const bool durationChosen = mergedBaseline.duration.has_value()
        || (globalProfile.duration.has_value()
            && !qFuzzyCompare(*globalProfile.duration, static_cast<qreal>(Defaults::animationDuration())));
    m_motionRuntime->setMovementCurve(curveChosen || durationChosen ? nullptr : MotionRuntime::flowSpring());
    if (!mergedBaseline.curve && globalProfile.curve) {
        mergedBaseline.curve = globalProfile.curve;
    }
    if (!mergedBaseline.duration.has_value() && globalProfile.duration.has_value()
        && !qFuzzyCompare(*globalProfile.duration, static_cast<qreal>(Defaults::animationDuration()))) {
        mergedBaseline.duration = globalProfile.duration;
    }
    if (!mergedBaseline.minDistance.has_value() && globalProfile.minDistance.has_value()) {
        mergedBaseline.minDistance = globalProfile.minDistance;
    }
    if (!mergedBaseline.sequenceMode.has_value() && globalProfile.sequenceMode.has_value()) {
        mergedBaseline.sequenceMode = globalProfile.sequenceMode;
    }
    if (!mergedBaseline.staggerInterval.has_value() && globalProfile.staggerInterval.has_value()) {
        mergedBaseline.staggerInterval = globalProfile.staggerInterval;
    }
    if (!mergedBaseline.presetName.has_value() && globalProfile.presetName.has_value()) {
        mergedBaseline.presetName = globalProfile.presetName;
    }
    m_motionRuntime->profileTree().setBaseline(mergedBaseline);
    if (m_animationController) {
        m_animationController->syncCompositorFlags();
    }
    if (m_compositor) {
        m_compositor->damageAllOutputs();
    }
}

void PlacementController::syncDecorationTreeFromSettings()
{
    if (!m_runtime || !m_runtime->settings()) {
        return;
    }
    const PhosphorSurfaceShaders::DecorationProfileTree tree = m_runtime->settings()->decorationProfileTree();
    if (m_surfaceController) {
        m_surfaceController->setDecorationTree(tree);
    }
    if (m_pointerController) {
        m_pointerController->setDecorationTree(tree);
    }
}

void PlacementController::syncDecorationPolicyFromSettings()
{
    if (!m_runtime || !m_runtime->settings()) {
        return;
    }
    auto* settings = m_runtime->settings();
    if (m_surfaceController) {
        SurfaceDecorationController::PerformancePolicy policy = m_surfaceController->performancePolicy();
        policy.animateFocusedOnly = settings->decorationAnimateFocusedOnly();
        policy.pauseWhenIdle = settings->decorationPauseWhenIdle();
        policy.idleTimeoutMs = static_cast<std::uint64_t>(std::max(0, settings->decorationIdleTimeoutSec())) * 1000ULL;
        policy.blurScaleMultiplier = settings->decorationBlurScaleMultiplier();
        policy.suppressWhileFullscreen = settings->decorationSuppressWhileFullscreen();
        m_surfaceController->setPerformancePolicy(policy);
    }
    if (m_pointerController) {
        PointerTrailController::PerformancePolicy ptrPolicy = m_pointerController->performancePolicy();
        ptrPolicy.suppressWhileFullscreen = settings->decorationSuppressWhileFullscreen();
        m_pointerController->setPerformancePolicy(ptrPolicy);
    }
}

void PlacementController::syncTabIndicatorConfigFromSettings()
{
    if (!m_compositor || !m_runtime || !m_runtime->settings()) {
        return;
    }
    using Defaults = PhosphorEngineRuntime::ConfigDefaults;
    auto* settings = m_runtime->settings();
    TabIndicatorConfig cfg = m_compositor->tabIndicatorConfig();
    cfg.enabled = settings->scrollingTabIndicatorEnabled();
    // ConfigDefaults uses 0 = Chips and 1 = Bar, which is the inverse of Phosphor::TabIndicatorStyle.
    cfg.style = (settings->scrollingTabIndicatorStyle() == Defaults::scrollingTabIndicatorStyleChips())
        ? TabIndicatorStyle::Chips
        : TabIndicatorStyle::Bar;
    const int pos = settings->scrollingTabIndicatorPosition();
    cfg.edge =
        (pos == Defaults::scrollingTabIndicatorPositionTop() || pos == Defaults::scrollingTabIndicatorPositionBottom())
        ? TabIndicatorEdge::Top
        : TabIndicatorEdge::Left;
    cfg.fraction = static_cast<float>(std::clamp<double>(settings->scrollingTabIndicatorLengthProportion(),
                                                         Defaults::scrollingTabIndicatorLengthProportionMin(),
                                                         Defaults::scrollingTabIndicatorLengthProportionMax()));
    cfg.spacingPx = std::clamp<std::int32_t>(settings->scrollingTabIndicatorGapsBetweenTabs(),
                                             Defaults::scrollingTabIndicatorGapsBetweenTabsMin(),
                                             Defaults::scrollingTabIndicatorGapsBetweenTabsMax());
    const std::int32_t widthPx =
        std::clamp<std::int32_t>(settings->scrollingTabIndicatorWidth(), Defaults::scrollingTabIndicatorWidthMin(),
                                 Defaults::scrollingTabIndicatorWidthMax());
    if (cfg.style == TabIndicatorStyle::Chips) {
        cfg.chipThicknessPx = widthPx;
    } else {
        cfg.barThicknessPx = widthPx;
    }
    // The design gives the space between the indicator and the window. The setting makes it larger or smaller.
    const std::int32_t extraGap = settings->scrollingTabIndicatorGap() - Defaults::scrollingTabIndicatorGap();
    cfg.barGapPx = std::max(0, TabIndicatorConfig{}.barGapPx + extraGap);
    cfg.chipGapPx = std::max(0, TabIndicatorConfig{}.chipGapPx + extraGap);
    const int radius = settings->scrollingTabIndicatorCornerRadius();
    // A negative value makes the ends round.
    const auto radiusPx = static_cast<std::uint16_t>(
        radius < 0 ? widthPx / 2 : std::clamp(radius, 0, Defaults::scrollingTabIndicatorCornerRadiusMax()));
    (cfg.style == TabIndicatorStyle::Chips ? cfg.chipRadiusPx : cfg.barRadiusPx) = radiusPx;
    m_compositor->setTabIndicatorConfig(cfg);
}

void PlacementController::syncGestureConfigFromSettings()
{
    if (!m_runtime || !m_runtime->settings()) {
        return;
    }
    const auto* const settings = m_runtime->settings();
    PhosphorEngine::TouchpadGestures::GestureConfig cfg;
    cfg.enabled = settings->gesturesEnabled();
    cfg.naturalScroll = settings->gesturesNaturalScroll();
    cfg.swipeThreshold = settings->gesturesSwipeThreshold();
    cfg.pinchThreshold = settings->gesturesPinchThreshold();
    cfg.axisLockDeadzone = settings->gesturesAxisLockDeadzone();
    cfg.panSensitivity = settings->gesturesPanSensitivity();
    cfg.bindings = PhosphorEngine::TouchpadGestures::bindingsFromVariantList(settings->gesturesBindings());
    if (!cfg.enabled) {
        m_pendingGestureConfig.reset();
        cancelActiveTouchpadGesture();
        m_gestureMachine.setConfig(cfg);
        return;
    }
    if (m_gesturePhase == GesturePhase::PendingSwipe || m_gesturePhase == GesturePhase::Claimed) {
        m_pendingGestureConfig = std::move(cfg);
        return;
    }
    m_pendingGestureConfig.reset();
    m_gestureMachine.setConfig(cfg);
}

void PlacementController::applyAnimationSetting()
{
    if (m_runtime && m_runtime->settings()) {
        setAnimationsRunning(m_runtime->settings()->animationsEnabled());
    }
}

void PlacementController::setAnimationsRunning(bool enabled)
{
    if (m_compositor) {
        EffectsConfig fx = m_compositor->effectsConfig();
        fx.animationsEnabled = enabled;
        m_compositor->setEffectsConfig(fx);
    }
    if (auto* const overlays = m_runtime ? m_runtime->overlayService() : nullptr) {
        // Test mode can keep the animations off.
        overlays->setAnimationsEnabled(enabled && !(m_compositor && m_compositor->animationsForcedOff()));
    }
}

void PlacementController::syncFacetSettingsToEffects()
{
    syncShaderAndMotionTreesFromSettings();
    syncDecorationTreeFromSettings();
    syncDecorationPolicyFromSettings();
    syncTabIndicatorConfigFromSettings();
    syncGestureConfigFromSettings();
}

void PlacementController::reloadWindowRules()
{
    if (!m_runtime || !m_runtime->ruleService()) {
        return;
    }
    const QString json = m_runtime->ruleService()->getAllRules();
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(json.toUtf8(), &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        m_ruleSet.clear();
    } else if (const auto parsed = PhosphorRules::RuleSet::fromJson(doc.object())) {
        (void)m_ruleSet.setRules(parsed->rules());
    } else {
        m_ruleSet.clear();
    }
    const PhosphorRules::RuleSet decSlice = PhosphorEngineRules::ExclusionRules::excludeDecorationsRulesFrom(m_ruleSet);
    (void)m_decorationExclusionRules.setRules(decSlice.rules());
    m_appearanceEvaluator.clearCache();
    m_verdictEvaluator.clearCache();
    m_openingEvaluator.clearCache();
    m_decorationExclusionEvaluator.clearCache();
    if (m_animationController) {
        QSet<QString> packs;
        for (const PhosphorRules::Rule& rule : m_ruleSet.rules()) {
            if (!rule.enabled) {
                continue;
            }
            for (const PhosphorRules::RuleAction& action : rule.actions) {
                if (action.type == PhosphorEngineRules::ActionType::OverrideAnimationShader) {
                    packs.insert(action.params.value(PhosphorEngineRules::ActionParam::EffectId).toString().trimmed());
                }
            }
        }
        m_animationController->setRulePacks(std::move(packs));
    }
    reevaluateAllWindowRules();
    Q_EMIT effectsReloaded();
}

PhosphorRules::WindowQuery PlacementController::buildWindowQuery(ViewId id) const
{
    PhosphorRules::WindowQuery q;
    if (!m_compositor || !id.isValid()) {
        return q;
    }
    const ViewHot* const vh = m_compositor->views().hot(id);
    const ViewCold* const vc = m_compositor->views().cold(id);
    if (!vh || !vc) {
        return q;
    }
    const QString appId = utf8ToQString(vc->appId);
    const QString title = utf8ToQString(vc->title);
    q.appId = appId;
    q.windowClass = appId;
    q.title = title;
    q.captionNormal = title;
    if (m_compositor->xdgToplevelTag().isActive()) {
        q.windowTag = utf8ToQString(vc->windowTag);
    }
    q.isSticky = vh->sticky;
    q.isFullscreen = m_compositor->isViewFullscreen(id);
    q.isMinimized = vh->minimized;
    q.isMaximized = m_compositor->isViewMaximized(id);
    q.isFocused = (m_compositor->activeView() == id);
    if (const auto snapIt = m_preRuleLayers.constFind(id.raw); snapIt != m_preRuleLayers.cend()) {
        q.keepAbove = snapIt->keepAbove;
        q.keepBelow = snapIt->keepBelow;
    } else {
        q.keepAbove = vh->keepAbove;
        q.keepBelow = vh->keepBelow;
    }
    q.hasDecoration = vh->serverDecorations && !vh->clientNoBorder;
    const RectI frame = m_compositor->viewFrameGeometry(id);
    q.width = frame.width;
    q.height = frame.height;
    q.positionX = frame.x;
    q.positionY = frame.y;
    const XdgToplevelHot* const tl = m_compositor->xdgToplevels().hot(vh->toplevel);
    const bool isTransient = tl != nullptr
        && (m_compositor->xdgToplevels().alive(tl->parent) || m_compositor->xdgToplevels().alive(tl->foreignParent));
    q.isTransient = isTransient;
    q.isModal = tl ? tl->isModal : false;
    q.windowType = m_compositor->isEffectiveDialog(vh->toplevel) ? PhosphorProtocol::WindowType::Dialog
                                                                 : PhosphorProtocol::WindowType::Normal;

    // A hidden tab counts where its group shows.
    q.screenId = screenIdForView(m_compositor->shownTabFor(id));
    if (m_runtime && m_runtime->settings()) {
        q.colorScheme = m_runtime->settings()->colorSchemeToken();
    }
    if (m_runtime && m_runtime->layoutManager()) {
        // Each part of a split screen has a size of its own.
        m_runtime->layoutManager()->stampScreenShape(q, engineScreenForView(id));
    }
    const std::uint32_t wsPos = m_compositor->workspacePosition(vh->workspace);
    q.virtualDesktop = vh->sticky ? 0 : (wsPos > 0 ? static_cast<int>(wsPos) : 1);

    const QString canonicalId = engineWindowIdForView(id);
    const bool isFloating = vh->floating;
    const QString snappedZone = (m_runtime && m_runtime->windowTracker())
        ? m_runtime->windowTracker()->getZoneForWindow(canonicalId)
        : QString();
    const bool isSnapped = !snappedZone.isEmpty();
    const EnginePlace place = enginePlaceFor(id);
    const bool isTiled = !isFloating && place.isHeld && place.isTiling();

    q.registeredValues.insert(PhosphorEngineRules::MatchField::IsFloating, isFloating);
    q.registeredValues.insert(PhosphorEngineRules::MatchField::IsSnapped, isSnapped);
    q.registeredValues.insert(PhosphorEngineRules::MatchField::Zone, snappedZone);
    q.registeredValues.insert(PhosphorEngineRules::MatchField::IsTiled, isTiled);
    QString modeToken;
    if (!isFloating) {
        if (place.mode == WorkspaceLayoutMode::Scroll) {
            modeToken = QString(PhosphorEngineRules::ModeToken::Scrolling);
        } else if (isTiled) {
            modeToken = QString(PhosphorEngineRules::ModeToken::Tiling);
        } else if (isSnapped) {
            modeToken = QString(PhosphorEngineRules::ModeToken::Snapping);
        }
    }
    q.registeredValues.insert(PhosphorEngineRules::MatchField::Mode, modeToken);
    return q;
}

bool PlacementController::effectiveKeepFloatingAboveForScreen(const QString& screenId) const
{
    if (!m_runtime || !m_runtime->settings()) {
        return false;
    }
    auto* settings = m_runtime->settings();
    if (m_tilingHandler && !screenId.isEmpty()) {
        if (m_tilingHandler->isScrollingScreen(screenId)) {
            return settings->scrollingKeepFloatingAbove();
        }
        if (isManagedScreen(screenId)) {
            return settings->autotileKeepFloatingAbove();
        }
    }
    return settings->snappingKeepFloatingAbove();
}

void PlacementController::evaluateWindowRules(ViewId id, bool isInitialOpen)
{
    if (!m_compositor || !id.isValid() || m_applyingRuleState) {
        return;
    }
    m_ruleScreens.insert(id.raw, engineScreenForView(id));
    // Structural surface shielding: never mutate layer-shell, lockscreen, popups,
    // drag icons, cursors, subsurfaces, or XWayland override-redirect surfaces.
    if (m_compositor->isRuleShieldedView(id)) {
        return;
    }
    const ViewHot* const vh = m_compositor->views().hot(id);
    const ViewCold* const vc = m_compositor->views().cold(id);
    if (!vh || !vc || !vh->mapped) {
        return;
    }

    PhosphorRules::WindowQuery query = buildWindowQuery(id);
    const QString canonicalId = canonicalIdForView(*vc);
    const WindowProperties chosen = windowProperties(id);
    const QScopedValueRollback<bool> guard(m_applyingRuleState, true);

    // 1. Verdict evaluator (Scope::Verdict). Honors Exclude only and is not canceled by ExcludeAnimations.
    // Higher-priority rules above a terminal exclusion keep their filled slots.
    const PhosphorRules::ResolvedActions verdictRes = resolveByKnownFacts(m_verdictEvaluator, query);
    if (isInitialOpen) {
        if (const auto fsAct = verdictRes.slot(QString(PhosphorEngineRules::ActionSlot::OpenFullscreen))) {
            const QJsonValue v = fsAct->params.value(PhosphorEngineRules::ActionParam::Value);
            if (v.isBool()) {
                const bool wantFs = v.toBool();
                if (wantFs || m_compositor->isViewFullscreen(id)) {
                    if (wantFs) {
                        m_fullscreenViews.insert(id.raw);
                    } else {
                        m_fullscreenViews.remove(id.raw);
                    }
                    (void)m_compositor->setViewFullscreen(id, wantFs);
                    query.isFullscreen = m_compositor->isViewFullscreen(id);
                }
            }
        }
    }

    float scrollFactor = 1.0f;
    if (const auto sfAct = verdictRes.slot(QString(PhosphorEngineRules::ActionSlot::ScrollFactor))) {
        const QJsonValue v = sfAct->params.value(PhosphorEngineRules::ActionParam::Value);
        if (v.isDouble() && std::isfinite(v.toDouble())) {
            scrollFactor = static_cast<float>(
                std::clamp(v.toDouble(), PhosphorEngineRules::MinScrollFactor, PhosphorEngineRules::MaxScrollFactor));
        }
    }
    (void)m_compositor->setViewScrollFactor(id, chosen.scrollFactor.value_or(scrollFactor));

    bool keepPlacement = false;
    if (const auto kpAct = verdictRes.slot(QString(PhosphorEngineRules::ActionSlot::KeepPlacement))) {
        const QJsonValue v = kpAct->params.value(PhosphorEngineRules::ActionParam::Value);
        keepPlacement = v.isBool() && v.toBool();
    }
    (void)m_compositor->setViewKeepPlacement(id, keepPlacement);

    // 2. Decoration exclusion slice (Exclude union ExcludeDecorations).
    const bool decExcluded = resolveByKnownFacts(m_decorationExclusionEvaluator, query).isExcluded();
    (void)m_compositor->setViewDecorationsExcluded(id, decExcluded);

    // 3. Appearance evaluator (Scope::Appearance). Honors Exclude and ExcludeAnimations.
    // Higher-priority rules above a terminal exclusion keep their filled slots.
    const PhosphorRules::ResolvedActions appRes = resolveByKnownFacts(m_appearanceEvaluator, query);
    const bool animExcluded = appRes.isExcluded();
    (void)m_compositor->setViewAnimationsExcluded(id, animExcluded);

    // 3a. SetOpacity.
    float opacity = 1.0f;
    if (const auto opAct = appRes.slot(QString(PhosphorEngineRules::ActionSlot::Opacity))) {
        const QJsonValue v = opAct->params.value(PhosphorEngineRules::ActionParam::Value);
        if (v.isDouble() && std::isfinite(v.toDouble())) {
            opacity = static_cast<float>(std::clamp(v.toDouble(), 0.0, 1.0));
        }
    }
    (void)m_compositor->setViewOpacity(id, chosen.opacity.value_or(opacity));

    // 3b. SetHideTitleBar maps to DecorationManager::setRuleOverride.
    if (m_decorationManager && !canonicalId.isEmpty()) {
        std::optional<bool> hideTitleBar;
        if (const auto htbAct = appRes.slot(QString(PhosphorEngineRules::ActionSlot::HideTitleBar))) {
            const QJsonValue v = htbAct->params.value(PhosphorEngineRules::ActionParam::Value);
            if (v.isBool()) {
                hideTitleBar = v.toBool();
            }
        }
        if (chosen.noBorder) {
            hideTitleBar = chosen.noBorder;
        }
        const bool hides = hideTitleBar.value_or(false);
        // A new map of a Wayland window has the size that its client chose now, and that one stays.
        const ViewHot* const now = m_compositor->views().hot(id);
        const bool keepsFrame = now && now->noBorder && (!isInitialOpen || now->isXwayland)
            && !m_compositor->isViewFullscreen(id) && !m_compositor->isViewMaximized(id);
        const auto before = keepsFrame ? m_host.windowSnapshot(PhosphorHost::toWindowId(id)) : std::nullopt;
        if (ViewHot* const live = m_compositor->views().hot(id)) {
            live->borderHiddenByRule = hides && live->serverDecorations;
        }
        if (const ViewHot* const live = m_compositor->views().hot(id);
            hides && live && !live->noBorder && m_decorationManager->isOwned(canonicalId)) {
            // The window has a border only since then. The manager hides it only for a window that it does not know.
            m_decorationManager->forgetWindow(canonicalId);
        }
        if (hideTitleBar) {
            m_ruledBorders.insert(id.raw);
            m_decorationManager->setRuleOverride(canonicalId, hideTitleBar);
        } else if (m_ruledBorders.remove(id.raw)) {
            m_decorationManager->setRuleOverride(canonicalId, std::nullopt);
        }
        if (const ViewHot* const live = m_compositor->views().hot(id);
            live && !m_decorationManager->isOwned(canonicalId)) {
            // The manager forgets a window that closes, and the same window can open again without its border.
            (void)m_compositor->setViewNoBorder(id, live->clientNoBorder);
        }
        if (const ViewHot* const live = m_compositor->views().hot(id); before && live && !live->noBorder) {
            // The border took the place of the content when it went, so it gives it back.
            const QRectF frame = before->pendingGeometry.isValid() ? before->pendingGeometry : before->frameGeometry;
            m_host.applyGeometry(PhosphorHost::toWindowId(id), frame,
                                 PhosphorCompositor::GeometryApplyFlags::Raw
                                     | PhosphorCompositor::GeometryApplyFlags::SkipAnimation);
        }
    }

    // 3c. SetWindowLayer and keepFloatingAbove default with pre-rule layer snapshot and restore.
    {
        std::optional<QString> layerToken;
        if (const auto layerAct = appRes.slot(QString(PhosphorEngineRules::ActionSlot::WindowLayer))) {
            const QJsonValue v = layerAct->params.value(PhosphorEngineRules::ActionParam::Value);
            if (v.isString()) {
                const QString tok = v.toString().trimmed();
                if (tok == PhosphorEngineRules::WindowLayerToken::Above
                    || tok == PhosphorEngineRules::WindowLayerToken::Normal
                    || tok == PhosphorEngineRules::WindowLayerToken::Below) {
                    layerToken = tok;
                }
            }
        }
        const ViewHot* const liveVh = m_compositor->views().hot(id);
        const bool wantKeepFloatingAbove = !layerToken.has_value() && !verdictRes.isExcluded() && liveVh
            && liveVh->floating && !m_compositor->isViewFullscreen(id)
            && m_compositor->isViewVisibleOnActiveWorkspace(id)
            && effectiveKeepFloatingAboveForScreen(engineScreenForView(id));
        if (layerToken.has_value() || wantKeepFloatingAbove || chosen.keepAbove || chosen.keepBelow) {
            if (!m_preRuleLayers.contains(id.raw) && liveVh) {
                m_preRuleLayers.insert(
                    id.raw, PreRuleLayerSnapshot{.keepAbove = liveVh->keepAbove, .keepBelow = liveVh->keepBelow});
            }
            bool targetAbove = false;
            bool targetBelow = false;
            if (layerToken.has_value()) {
                if (*layerToken == PhosphorEngineRules::WindowLayerToken::Above) {
                    targetAbove = true;
                } else if (*layerToken == PhosphorEngineRules::WindowLayerToken::Below) {
                    targetBelow = true;
                }
            } else if (wantKeepFloatingAbove) {
                targetAbove = true;
            } else {
                const PreRuleLayerSnapshot before = m_preRuleLayers.value(id.raw);
                targetAbove = before.keepAbove;
                targetBelow = before.keepBelow;
            }
            targetAbove = chosen.keepAbove.value_or(targetAbove);
            targetBelow = chosen.keepBelow.value_or(targetBelow);
            if (targetAbove && targetBelow) {
                // A window has one layer, and the one of the command wins.
                targetAbove = chosen.keepAbove.value_or(false);
                targetBelow = !targetAbove;
            }
            if (const auto own = m_preRuleLayers.find(id.raw); own != m_preRuleLayers.end()) {
                own->ruleAbove = targetAbove;
                own->ruleBelow = targetBelow;
            }
            // Write BOTH flags explicitly so a layer flip can never leave a stale opposite flag.
            (void)m_compositor->setViewKeepAbove(id, targetAbove);
            (void)m_compositor->setViewKeepBelow(id, targetBelow);
        } else if (const auto snapIt = m_preRuleLayers.constFind(id.raw); snapIt != m_preRuleLayers.cend()) {
            const PreRuleLayerSnapshot snap = snapIt.value();
            m_preRuleLayers.remove(id.raw);
            (void)m_compositor->setViewKeepAbove(id, snap.keepAbove);
            (void)m_compositor->setViewKeepBelow(id, snap.keepBelow);
        }
    }

    // 3d. Animation shader, timing, and curve overrides.
    if (m_animationController || m_motionRuntime) {
        AnimationPackController::ViewRuleOverrides animOv;
        animOv.excluded = animExcluded;
        QHash<QString, MotionRuntime::EventMotionOverride> motionOv;

        const QStringList slots = appRes.filledSlots();
        for (const QString& slotId : slots) {
            if (slotId.startsWith(PhosphorEngineRules::ActionSlot::AnimShaderPrefix)) {
                const QString eventPath = slotId.mid(PhosphorEngineRules::ActionSlot::AnimShaderPrefix.size());
                if (const auto act = appRes.slot(slotId); act && !eventPath.isEmpty()) {
                    AnimationPackController::ViewShaderOverride ov;
                    ov.effectId = act->params.value(PhosphorEngineRules::ActionParam::EffectId).toString().trimmed();
                    ov.explicitlyCleared = ov.effectId.isEmpty() || ov.effectId == QLatin1StringView("none");
                    ov.presetId = act->params.value(PhosphorEngineRules::ActionParam::PresetId).toString().trimmed();
                    if (act->params.value(PhosphorEngineRules::ActionParam::Params).isObject()) {
                        ov.params =
                            act->params.value(PhosphorEngineRules::ActionParam::Params).toObject().toVariantMap();
                    }
                    animOv.eventOverrides.insert(eventPath, std::move(ov));
                }
            } else if (slotId.startsWith(PhosphorEngineRules::ActionSlot::AnimTimingPrefix)) {
                const QString eventPath = slotId.mid(PhosphorEngineRules::ActionSlot::AnimTimingPrefix.size());
                if (const auto act = appRes.slot(slotId); act && !eventPath.isEmpty()) {
                    const QJsonValue durVal = act->params.value(PhosphorEngineRules::ActionParam::DurationMs);
                    if (durVal.isDouble() && std::isfinite(durVal.toDouble()) && durVal.toDouble() > 0.0) {
                        motionOv[eventPath].durationMs =
                            std::clamp(durVal.toDouble(), PhosphorEngineRules::MinAnimationDurationMs,
                                       PhosphorEngineRules::MaxAnimationDurationMs);
                    }
                }
            } else if (slotId.startsWith(PhosphorEngineRules::ActionSlot::AnimCurvePrefix)) {
                const QString eventPath = slotId.mid(PhosphorEngineRules::ActionSlot::AnimCurvePrefix.size());
                if (const auto act = appRes.slot(slotId); act && !eventPath.isEmpty()) {
                    const QString curveStr =
                        act->params.value(PhosphorEngineRules::ActionParam::Curve).toString().trimmed();
                    if (!curveStr.isEmpty()) {
                        motionOv[eventPath].curveSpec = curveStr;
                    }
                }
            }
        }

        if (m_animationController) {
            m_animationController->setViewRuleOverrides(id, std::move(animOv));
        }
        if (m_motionRuntime) {
            m_motionRuntime->setViewMotionOverrides(id, std::move(motionOv));
        }
    }

    // 3e. Surface decoration chain, border, and opacity-tint overrides.
    if (m_surfaceController) {
        SurfaceDecorationController::ViewRuleOverrides decOv;
        decOv.excluded = decExcluded;
        if (!decExcluded) {
            if (const auto chainAct = appRes.slot(QString(PhosphorEngineRules::ActionSlot::DecorationChain))) {
                const QJsonValue chainVal = chainAct->params.value(PhosphorEngineRules::ActionParam::Chain);
                if (chainVal.isArray()) {
                    decOv.hasChainOverride = true;
                    const QJsonArray arr = chainVal.toArray();
                    for (const QJsonValue& item : arr) {
                        const QString pid = item.toString().trimmed();
                        if (!pid.isEmpty()) {
                            decOv.chainOverride.append(pid);
                        }
                    }
                    if (chainAct->params.value(PhosphorEngineRules::ActionParam::PresetIds).isObject()) {
                        const QJsonObject pObj =
                            chainAct->params.value(PhosphorEngineRules::ActionParam::PresetIds).toObject();
                        for (auto it = pObj.constBegin(); it != pObj.constEnd(); ++it) {
                            const QString presetId = it.value().toString().trimmed();
                            if (!presetId.isEmpty()) {
                                decOv.chainPresetIds.insert(it.key(), presetId);
                            }
                        }
                    }
                    if (chainAct->params.value(PhosphorEngineRules::ActionParam::Params).isObject()) {
                        decOv.chainParams =
                            chainAct->params.value(PhosphorEngineRules::ActionParam::Params).toObject().toVariantMap();
                    }
                }
            }

            if (const auto bv = appRes.slot(QString(PhosphorEngineRules::ActionSlot::BorderVisible))) {
                if (bv->params.value(PhosphorEngineRules::ActionParam::Value).isBool()) {
                    decOv.borderVisible = bv->params.value(PhosphorEngineRules::ActionParam::Value).toBool();
                }
            }
            if (const auto bw = appRes.slot(QString(PhosphorEngineRules::ActionSlot::BorderWidth))) {
                const QJsonValue v = bw->params.value(PhosphorEngineRules::ActionParam::Value);
                if (v.isDouble() && std::isfinite(v.toDouble())) {
                    decOv.borderWidth = static_cast<int>(
                        std::lround(std::clamp(v.toDouble(), 0.0, PhosphorEngineRules::MaxBorderWidth)));
                }
            }
            if (const auto br = appRes.slot(QString(PhosphorEngineRules::ActionSlot::BorderRadius))) {
                const QJsonValue v = br->params.value(PhosphorEngineRules::ActionParam::Value);
                if (v.isDouble() && std::isfinite(v.toDouble())) {
                    decOv.borderRadius = static_cast<int>(
                        std::lround(std::clamp(v.toDouble(), 0.0, PhosphorEngineRules::MaxBorderRadius)));
                }
            }
            if (const auto bca = appRes.slot(QString(PhosphorEngineRules::ActionSlot::BorderColorActive))) {
                const QString col = bca->params.value(PhosphorEngineRules::ActionParam::Value).toString().trimmed();
                if (!col.isEmpty()) {
                    decOv.borderColorActive = col;
                }
            }
            if (const auto bci = appRes.slot(QString(PhosphorEngineRules::ActionSlot::BorderColorInactive))) {
                const QString col = bci->params.value(PhosphorEngineRules::ActionParam::Value).toString().trimmed();
                if (!col.isEmpty()) {
                    decOv.borderColorInactive = col;
                }
            }
            if (const auto otv = appRes.slot(QString(PhosphorEngineRules::ActionSlot::OpacityTintVisible))) {
                if (otv->params.value(PhosphorEngineRules::ActionParam::Value).isBool()) {
                    decOv.opacityTintVisible = otv->params.value(PhosphorEngineRules::ActionParam::Value).toBool();
                }
            }
            if (const auto ts = appRes.slot(QString(PhosphorEngineRules::ActionSlot::TintStrength))) {
                const QJsonValue v = ts->params.value(PhosphorEngineRules::ActionParam::Value);
                if (v.isDouble() && std::isfinite(v.toDouble())) {
                    decOv.tintStrength = std::clamp(v.toDouble(), 0.0, 1.0);
                }
            }
            if (const auto tc = appRes.slot(QString(PhosphorEngineRules::ActionSlot::TintColor))) {
                const QString col = tc->params.value(PhosphorEngineRules::ActionParam::Value).toString().trimmed();
                if (!col.isEmpty()) {
                    decOv.tintColor = col;
                }
            }
        }
        m_surfaceController->setViewRuleOverrides(id, std::move(decOv));
    }
}

bool PlacementController::isPlacedByLayout(ViewId id) const
{
    if (enginePlaceFor(id).isHeld) {
        return true;
    }
    const auto* const windows = m_runtime ? m_runtime->windowTracker() : nullptr;
    // The engine keeps the tile of a minimized window as a float.
    return windows && windows->service() && windows->service()->isSuspensionFloat(engineWindowIdForView(id));
}

WindowProperties PlacementController::windowProperties(ViewId id) const
{
    return m_windowProperties.value(id.raw);
}

bool PlacementController::setWindowProperties(ViewId id, const WindowProperties& properties)
{
    const ViewHot* const vh = m_compositor ? m_compositor->views().hot(id) : nullptr;
    if (!m_running || !vh || !vh->mapped || !m_liveViews.contains(id.raw) || m_compositor->isRuleShieldedView(id)) {
        return false;
    }
    if (properties == WindowProperties{}) {
        m_windowProperties.remove(id.raw);
    } else {
        m_windowProperties.insert(id.raw, properties);
    }
    evaluateWindowRules(id, /*isInitialOpen=*/false);
    return true;
}

void PlacementController::reevaluateAllWindowRules()
{
    if (!m_compositor) {
        return;
    }
    const QList<std::uint64_t> liveCopy = m_liveViews.values();
    for (const std::uint64_t raw : liveCopy) {
        evaluateWindowRules(ViewId{raw}, /*isInitialOpen=*/false);
    }
}

void PlacementController::clearWindowRuleState(ViewId id)
{
    m_preRuleLayers.remove(id.raw);
    m_ruledBorders.remove(id.raw);
    if (ViewHot* const vh = m_compositor ? m_compositor->views().hot(id) : nullptr) {
        vh->borderHiddenByRule = false;
    }
    m_windowProperties.remove(id.raw);
    if (m_lastFocusedView == id) {
        m_lastFocusedView = {};
    }
    if (m_motionRuntime) {
        m_motionRuntime->clearViewMotionOverrides(id);
    }
    if (m_animationController) {
        m_animationController->clearViewRuleOverrides(id);
    }
    if (m_surfaceController) {
        m_surfaceController->clearViewRuleOverrides(id);
    }
}

ViewId PlacementController::resolveViewByWindowId(const QString& windowId) const noexcept
{
    if (!m_compositor || windowId.isEmpty()) {
        return {};
    }
    const QByteArray utf8 = windowId.toUtf8();
    const std::string_view utf8View(utf8.constData(), static_cast<std::size_t>(utf8.size()));
    const ViewId direct = m_compositor->viewIdFromStableId(utf8View);
    if (direct.isValid()) {
        return direct;
    }
    const ViewId directForeign = m_compositor->viewIdFromForeignIdentifier(utf8View);
    if (directForeign.isValid()) {
        return directForeign;
    }
    // Also tolerate composite "appId|stableId" keys emitted by WindowTracker.
    const qsizetype pipe = windowId.lastIndexOf(QLatin1Char('|'));
    if (pipe >= 0 && pipe + 1 < windowId.size()) {
        const QByteArray suffix = windowId.mid(pipe + 1).toUtf8();
        const std::string_view suffixView(suffix.constData(), static_cast<std::size_t>(suffix.size()));
        const ViewId bySuffix = m_compositor->viewIdFromStableId(suffixView);
        if (bySuffix.isValid()) {
            return bySuffix;
        }
        const ViewId bySuffixForeign = m_compositor->viewIdFromForeignIdentifier(suffixView);
        if (bySuffixForeign.isValid()) {
            return bySuffixForeign;
        }
    }
    bool ok = false;
    const quint64 raw = windowId.toULongLong(&ok);
    if (ok && raw != 0) {
        const ViewId vid{raw};
        if (m_compositor->views().alive(vid)) {
            return vid;
        }
    }
    return {};
}

QString PlacementController::canonicalIdForView(const ViewCold& vc) const
{
    return canonicalIdFromTexts(utf8ToQString(vc.stableId), utf8ToQString(vc.appId));
}

const QString& PlacementController::idText(IdText& cache, std::string_view utf8) const
{
    if (cache.utf8 != utf8 || (cache.text.isNull() && !utf8.empty())) {
        cache.utf8.assign(utf8);
        cache.text = utf8ToQString(utf8);
        ++m_idTextConversions;
    }
    return cache.text;
}

QString PlacementController::canonicalIdFromTexts(const QString& stableId, const QString& appId,
                                                  CompositeIdCache* compositeCache) const
{
    if (m_runtime && m_runtime->windowTracker()) {
        const QString shadow = m_runtime->windowTracker()->shadowWindowId(stableId);
        if (shadow.contains(QLatin1Char('|'))) {
            return shadow;
        }
    }
    if (compositeCache) {
        return compositeCache->get(stableId, appId);
    }
    return appId.isEmpty() ? stableId : PhosphorIdentity::WindowId::buildCompositeId(appId, stableId);
}

const QString& CompositeIdCache::get(const QString& stable, const QString& app)
{
    if (!valid || stableId != stable || appId != app) {
        stableId = stable;
        appId = app;
        composite = app.isEmpty() ? stable : PhosphorIdentity::WindowId::buildCompositeId(app, stable);
        valid = true;
    }
    return composite;
}

QString PlacementController::canonicalIdForView(ViewId id) const
{
    if (!m_compositor || !id.isValid()) {
        return {};
    }
    const ViewCold* const vc = m_compositor->views().cold(id);
    return vc ? canonicalIdForView(*vc) : QString();
}

QString PlacementController::screenIdForOutput(OutputId id) const
{
    const OutputCold* const oc = m_compositor ? m_compositor->outputs().cold(id) : nullptr;
    return oc ? PhosphorScreens::ScreenIdentity::idForName(utf8ToQString(oc->name)) : QString();
}

QString PlacementController::screenIdForView(ViewId id) const
{
    if (!m_compositor) {
        return {};
    }
    const ViewHot* const vh = m_compositor->views().hot(id);
    if (!vh) {
        return {};
    }
    if (const OutputCold* const oc = m_compositor->outputs().cold(vh->output)) {
        return PhosphorScreens::ScreenIdentity::idForName(utf8ToQString(oc->name));
    }
    return {};
}

void PlacementController::snapChosenWindow(const QString& windowId, const QString& zoneId, const QRect& zone)
{
    auto* const snap = m_runtime ? m_runtime->snapService() : nullptr;
    auto* const overlay = m_runtime ? m_runtime->overlayControlService() : nullptr;
    if (!snap || !overlay || !m_runtime->windowTracker() || !m_runtime->screenManager()) {
        return;
    }
    // The zone tells the screen. The window can be on another one.
    const QString screenId = zone.isValid() ? m_runtime->screenManager()->effectiveScreenAt(zone.center()) : QString();
    if (!screenId.isEmpty()) {
        snap->moveWindowToZoneOnScreen(windowId, zoneId, screenId);
    }
    if (!m_runtime->windowTracker()->service()->zonesForWindow(windowId).contains(zoneId)) {
        // Nothing moved, for example because the window closed. Without this,
        // Snap Assist stays and its card does nothing. The call is queued,
        // because this code can run in the click on that card.
        QMetaObject::invokeMethod(overlay, &PhosphorEngineRuntime::OverlayControlService::hideSnapAssist,
                                  Qt::QueuedConnection);
        return;
    }
    // The snap closed Snap Assist. It comes back for the zones that are empty.
    if (m_snapAssistHandler) {
        m_snapAssistHandler->showContinuationIfNeeded(screenId, windowId);
    }
}

QString PlacementController::screenIdAtRect(const RectI& rect) const
{
    if (!m_compositor || rect.isEmpty()) {
        return {};
    }
    const std::int32_t cx = rect.x + rect.width / 2;
    const std::int32_t cy = rect.y + rect.height / 2;
    for (const OutputId oid : m_compositor->outputs().ids()) {
        const OutputHot* const oh = m_compositor->outputs().hot(oid);
        const OutputCold* const oc = m_compositor->outputs().cold(oid);
        if (!oh || !oc || !oh->enabled) {
            continue;
        }
        const RectI g = oh->logicalGeometry;
        if (cx >= g.x && cx < g.x + g.width && cy >= g.y && cy < g.y + g.height) {
            return PhosphorScreens::ScreenIdentity::idForName(utf8ToQString(oc->name));
        }
    }
    return {};
}

void PlacementController::settleDroppedView(ViewId id)
{
    if (!m_compositor || !m_compositor->views().alive(id) || !m_tilingHandler || !m_screenChangeHandler) {
        return;
    }
    const QString held = enginePlaceFor(id).screenId;
    // The engine can have put the window on another output, and its client did not answer that layout yet.
    const LayoutTransactionEntry* const waiting =
        m_compositor->layoutTransactions().entryFor(m_compositor->shownTabFor(id));
    const QString screenId = screenPartOf(
        id, waiting && waiting->output.isValid() ? screenIdForOutput(waiting->output) : screenIdForView(id));
    if (held.isEmpty() || screenId.isEmpty() || held == screenId) {
        return;
    }
    if (!PhosphorIdentity::VirtualScreenId::isVirtual(held)
        && !PhosphorIdentity::VirtualScreenId::isVirtual(screenId)) {
        // The engines and the workspaces follow a window from one whole output to another.
        return;
    }
    const ViewId holder = tileHolderFor(id);
    const ViewHot* const vh = m_compositor->views().hot(id);
    if (vh && vh->floating) {
        // An engine that tiles there takes the window as a floating one.
        if (auto* const windows = m_runtime->windowTracker();
            windows && windows->dragEndedOnScreen(canonicalIdForView(holder), screenId, /*floatIfSnapped=*/true)) {
            return;
        }
    } else {
        (void)m_tilingHandler->handleWindowScreenCrossing(canonicalIdForView(holder), held, screenId,
                                                          minSizeForEngines(id), /*eligibleForTiling=*/true);
        syncTiledStates();
    }
    m_screenChangeHandler->reportCrossing(PhosphorHost::toWindowId(holder), held, screenId);
    queueZoneFrames();
}

bool PlacementController::isManagedScreen(const QString& screenId) const
{
    if (!m_tilingHandler || screenId.isEmpty()) {
        return false;
    }
    if (m_tilingHandler->isManagedScreen(screenId)) {
        return true;
    }
    if (PhosphorIdentity::VirtualScreenId::isVirtual(screenId)) {
        // Another part of the output says nothing about this one.
        return m_tilingHandler->isManagedScreen(PhosphorIdentity::VirtualScreenId::extractPhysicalId(screenId));
    }
    const QSet<QString>& managedScreens = m_tilingHandler->managedScreens();
    for (const QString& managed : managedScreens) {
        if (PhosphorIdentity::VirtualScreenId::samePhysical(managed, screenId)) {
            return true;
        }
    }
    return false;
}

QString PlacementController::cachedCanonicalId(ViewId id) const
{
    const ViewCold* const vc = m_compositor->views().cold(id);
    if (!vc) {
        return {};
    }
    // Only a view that the controller tracks as live gets a cache row: handleViewDestroyed() erases
    // the row, and a query for a view on its way out (a script hook can make one) must not add it
    // again.
    ViewIdTexts scratch;
    ViewIdTexts& texts = m_liveViews.contains(id.raw) ? m_viewIdTexts[id] : scratch;
    const QString& stableId = idText(texts.stableId, vc->stableId);
    const QString& appId = idText(texts.appId, vc->appId);
    return canonicalIdFromTexts(stableId, appId, &texts.composite);
}

QString PlacementController::screenPartOf(ViewId id, const QString& screenId) const
{
    const auto* const screens = m_runtime ? m_runtime->screenManager() : nullptr;
    if (!screens || !m_compositor || screenId.isEmpty() || !screens->hasVirtualScreens(screenId)) {
        return screenId;
    }
    // A hidden tab is where its group is, and a maximized window is where its own place is.
    const ViewId shown = m_compositor->shownTabFor(id);
    const RectI own = m_compositor->ownFrame(shown);
    RectI frame = own;
    if (const ViewHot* const vh = m_compositor->views().hot(shown); vh && own.isEmpty()) {
        // A window that waits for a size from its client has no frame of its own. viewFrameGeometry() would ask for the
        // place in the engine, and that asks for the part again. A fullscreen window has no border.
        frame = m_compositor->isViewFullscreen(shown) ? vh->geometry : m_compositor->placeFrame(shown, vh->geometry);
    }
    if (frame.isEmpty()) {
        return screenId;
    }
    // The window tracker takes the same center, and both must name the same part.
    const QString part =
        screens->virtualScreenAt(QRect(frame.x, frame.y, frame.width, frame.height).center(), screenId);
    return part.isEmpty() ? screenId : part;
}

QString PlacementController::engineScreenFor(ViewId id, const QString& screenId) const
{
    const auto* const screens = m_runtime ? m_runtime->screenManager() : nullptr;
    if (!screens || screenId.isEmpty() || !screens->hasVirtualScreens(screenId)) {
        return screenId;
    }
    // The part that holds the window has it, also when the frame of the window is over another part. A floating window
    // is where the user put it.
    const ViewHot* const vh = m_compositor ? m_compositor->views().hot(m_compositor->shownTabFor(id)) : nullptr;
    const QString held = vh && vh->floating ? QString() : enginePlaceFor(id).screenId;
    return PhosphorIdentity::VirtualScreenId::samePhysical(held, screenId) ? held : screenPartOf(id, screenId);
}

QString PlacementController::engineScreenForView(ViewId id) const
{
    return engineScreenFor(id, screenIdForView(m_compositor ? m_compositor->shownTabFor(id) : id));
}

PlacementController::EnginePlace PlacementController::enginePlaceFor(ViewId id, WorkspaceId on) const
{
    // A tab group is one window for the engine. It is where the tab that shows is, and the engine knows it by its
    // first tab.
    const ViewId shown = m_compositor ? m_compositor->shownTabFor(id) : id;
    const ViewHot* const vh = m_compositor ? m_compositor->views().hot(shown) : nullptr;
    if (!vh) {
        return {};
    }
    // The frame path asks this for each mapped view, so it takes the QString ids from the caches.
    const OutputCold* const oc = m_compositor->outputs().cold(vh->output);
    const QString ownScreen =
        oc ? PhosphorScreens::ScreenIdentity::idForName(idText(m_outputNameTexts[vh->output], oc->name)) : QString();
    const auto modeOn = [&](const QString& screenId, WorkspaceId heldOn) {
        const bool isOwn =
            screenId == ownScreen || PhosphorIdentity::VirtualScreenId::samePhysical(screenId, ownScreen);
        const OutputId output = isOwn ? vh->output : outputIdForScreenId(screenId);
        if (!output.isValid()) {
            return isOwn ? cachedLayoutMode(vh->workspace, screenId) : WorkspaceLayoutMode::Default;
        }
        const WorkspaceId active = on.isValid() && isOwn ? on : m_compositor->activeWorkspaceForOutput(output);
        if (m_compositor->isViewOnWorkspace(shown, active)) {
            return cachedLayoutMode(active, screenId);
        }
        // Each output can have its own workspaces, so the window can have one of the output that it goes to.
        return cachedLayoutMode(isOwn || !heldOn.isValid() ? vh->workspace : heldOn, screenId);
    };

    const QString owner = m_running && m_runtime ? cachedCanonicalId(tileHolderFor(id)) : QString();
    if (!owner.isEmpty()) {
        // An engine keeps a window for later when another mode takes the workspace over, so the mode decides. The
        // window can still be on its way to the screen that the engine names.
        const auto heldBy = [&](const PhosphorEngine::PlacementEngineBase* engine, bool scrolls) {
            const auto key = engine ? engine->heldKeyForWindow(owner) : std::nullopt;
            EnginePlace place;
            if (key) {
                const WorkspaceId heldOn = m_compositor->workspaceAtPosition(static_cast<std::uint32_t>(key->desktop));
                place = {key->screenId, modeOn(key->screenId, heldOn), engine->isWindowTiled(owner)};
            }
            return place.isTiling() && (place.mode == WorkspaceLayoutMode::Scroll) == scrolls ? place : EnginePlace{};
        };
        if (const EnginePlace tile = heldBy(m_runtime->autotileEngine(), /*scrolls=*/false); tile.isTiling()) {
            return tile;
        }
        if (const EnginePlace column = heldBy(m_runtime->scrollEngine(), /*scrolls=*/true); column.isTiling()) {
            return column;
        }
        if (auto* const windows = m_runtime->windowTracker(); windows && !windows->getZoneForWindow(owner).isEmpty()) {
            const QString screenId = windows->service()->screenForWindow(owner);
            if (!screenId.isEmpty() && modeOn(screenId, WorkspaceId{}) == WorkspaceLayoutMode::Snap) {
                return {screenId, WorkspaceLayoutMode::Snap, /*isHeld=*/true};
            }
        }
    }
    const QString screenId = screenPartOf(id, ownScreen);
    return {screenId, modeOn(screenId, WorkspaceId{}), /*isHeld=*/false};
}

WorkspaceLayoutMode PlacementController::cachedLayoutMode(WorkspaceId workspace, const QString& screenId) const
{
    QHash<QString, WorkspaceLayoutMode>& modes = m_layoutModes[workspace.raw];
    auto it = modes.constFind(screenId);
    if (it == modes.cend()) {
        it = modes.insert(screenId, runningLayoutMode(workspace, screenId));
    }
    return *it;
}

bool PlacementController::isViewManagedByPlacement(ViewId id) const
{
    const ViewHot* const vh = m_compositor ? m_compositor->views().hot(id) : nullptr;
    return vh && !vh->floating && enginePlaceFor(id).isTiling();
}

RectI PlacementController::cropFor(ViewId id) const
{
    const QHash<QString, StripCrop>& crops = stripCrops();
    if (crops.isEmpty()) {
        return {};
    }
    const EnginePlace place = enginePlaceFor(id);
    const ViewHot* const vh = m_compositor->views().hot(id);
    // While the outputs change, the engine hears later that the user sent the window to another output. It shows there.
    const StripCrop crop =
        place.mode == WorkspaceLayoutMode::Scroll && place.isHeld ? crops.value(place.screenId) : StripCrop{};
    return vh && vh->output == crop.output ? crop.area : RectI{};
}

const QHash<QString, PlacementController::StripCrop>& PlacementController::stripCrops() const
{
    if (m_stripCrops) {
        return *m_stripCrops;
    }
    QHash<QString, StripCrop>& crops = m_stripCrops.emplace();
    const auto* const scrolling = m_runtime ? m_runtime->scrollingService() : nullptr;
    const auto* const screens = m_runtime ? m_runtime->screenManager() : nullptr;
    if (!m_running || !m_compositor || !scrolling || !screens) {
        return crops;
    }
    const auto& outputs = m_compositor->outputs();
    const auto isOn = [&outputs](OutputId id) {
        return outputs.hot(id)->enabled;
    };
    const bool hasNeighbor = std::ranges::count_if(outputs.ids(), isOn) > 1;
    const QStringList cropping = scrolling->scrollEffectBehaviour()
                                     .value(PhosphorEngineRuntime::ScrollingService::cropStraddlersKey())
                                     .toStringList();
    for (const QString& screenId : cropping) {
        const OutputId output = outputIdForScreenId(screenId);
        const OutputHot* const oh = outputs.hot(output);
        if (!oh || !oh->enabled) {
            continue;
        }
        if (PhosphorIdentity::VirtualScreenId::isVirtual(screenId)) {
            const QRect part = screens->screenGeometry(screenId);
            crops.insert(screenId, {RectI{part.x(), part.y(), part.width(), part.height()}, output});
        } else if (hasNeighbor) {
            crops.insert(screenId, {oh->logicalGeometry, output});
        }
    }
    return crops;
}

bool PlacementController::isPlacedByZone(ViewId id) const
{
    const ViewHot* const vh = m_compositor ? m_compositor->views().hot(id) : nullptr;
    if (!vh || vh->floating) {
        return false;
    }
    const EnginePlace place = enginePlaceFor(id);
    return place.isHeld && place.mode == WorkspaceLayoutMode::Snap;
}

void PlacementController::updateZoneFrame(ViewId id, const RectI& nextFrame)
{
    takeFrameOfPlace(id, nextFrame);
    queueZoneFrames();
}

void PlacementController::takeFrameOfPlace(ViewId id, const RectI& nextFrame)
{
    const ViewId shown = m_compositor->shownTabFor(id);
    const ViewHot* const vh = m_compositor->views().hot(shown);
    if (!vh) {
        return;
    }
    // A window that the user holds takes no geometry, and a state without a new frame keeps its place.
    const bool isInState = m_compositor->isViewMaximized(shown) || m_compositor->isViewFullscreen(shown);
    const bool takesFrame = !vh->interactiveMoving && !vh->interactiveResizing && (!nextFrame.isEmpty() || !isInState);
    m_compositor->setViewZoneFrame(shown, isPlacedByZone(shown) || isViewManagedByPlacement(shown),
                                   /*fits=*/!takesFrame);
}

void PlacementController::queueZoneFrames()
{
    if (!m_running) {
        return;
    }
    // The engine reports a zone before it sends the geometry, and that goes first, so the client gets one size. The
    // engine also queues its message about the screens that begin to tile. The second call comes after that message.
    // A later request takes the place of this one, because its message can be later too.
    const std::uint64_t request = ++m_zoneFramesRequest;
    QMetaObject::invokeMethod(
        this,
        [this, request]() {
            QMetaObject::invokeMethod(
                this,
                [this, request]() {
                    if (request == m_zoneFramesRequest) {
                        syncZoneFrames();
                    }
                },
                Qt::QueuedConnection);
        },
        Qt::QueuedConnection);
}

void PlacementController::syncZoneFrames()
{
    m_releasedTiles.clear();
    if (std::exchange(m_reportsFloatsInView, false)) {
        reportRefusedFloatsInView();
    }
    const QSet<std::uint64_t> live = m_liveViews;
    for (const std::uint64_t raw : live) {
        const ViewId id{raw};
        // A tile in view already got its frame with the geometry of the engine. A hidden one gets it here.
        if (m_running && m_compositor && m_compositor->views().alive(id) && m_compositor->shownTabFor(id) == id) {
            m_compositor->setViewZoneFrame(id, isPlacedByZone(id) || isViewManagedByPlacement(id));
        }
    }
    // A geometry that changed nothing sent no configure.
    syncTiledStates();
}

bool PlacementController::scrollAxisVerticalForScreen(const QString& screenId) const
{
    if (!m_runtime || !m_runtime->scrollingService() || screenId.isEmpty()) {
        return false;
    }
    const QVariantMap behaviour = m_runtime->scrollingService()->scrollEffectBehaviour();
    const QStringList verticalScreens =
        behaviour.value(PhosphorEngineRuntime::ScrollingService::verticalAxisKey()).toStringList();
    if (verticalScreens.contains(screenId)) {
        return true;
    }
    for (const QString& entry : verticalScreens) {
        if (PhosphorIdentity::VirtualScreenId::samePhysical(entry, screenId)) {
            return true;
        }
    }
    return false;
}

OutputId PlacementController::outputIdForScreenId(const QString& screenId) const noexcept
{
    if (!m_compositor || screenId.isEmpty()) {
        return {};
    }
    for (const OutputId oid : m_compositor->outputs().ids()) {
        const OutputHot* const oh = m_compositor->outputs().hot(oid);
        const OutputCold* const oc = m_compositor->outputs().cold(oid);
        if (!oh || !oc || !oh->enabled) {
            continue;
        }
        const QString name = utf8ToQString(oc->name);
        const QString canonical = PhosphorScreens::ScreenIdentity::idForName(name);
        if (canonical == screenId || name == screenId
            || PhosphorIdentity::VirtualScreenId::samePhysical(canonical, screenId)) {
            return oid;
        }
    }
    return {};
}

QSize PlacementController::effectiveMinSizeForView(ViewId id) const
{
    if (!m_compositor) {
        return {};
    }
    const ViewSizeHints hints = m_compositor->effectiveViewSizeHints(id);
    // The tile insets, not the current ones: the engines lay the window out as a tile, and a
    // minimum that changed with the float state could float and tile a window that sits at
    // the edge of fitting over and over.
    const ExclusiveInsets insets = m_compositor->viewTileDecorationInsets(id);
    const auto addClamped = [](std::int32_t base, std::int64_t inset) noexcept -> int {
        if (base <= 0) {
            return 0;
        }
        const std::int64_t sum = static_cast<std::int64_t>(base) + inset;
        return static_cast<int>(
            std::min<std::int64_t>(sum, static_cast<std::int64_t>(std::numeric_limits<int>::max())));
    };
    return QSize(
        addClamped(hints.minWidth, static_cast<std::int64_t>(insets.left) + static_cast<std::int64_t>(insets.right)),
        addClamped(hints.minHeight, static_cast<std::int64_t>(insets.top) + static_cast<std::int64_t>(insets.bottom)));
}

QSize PlacementController::minSizeForEngines(ViewId id)
{
    const QSize minSize = effectiveMinSizeForView(id);
    m_reportedMinSizes.insert(id.raw, minSize);
    return minSize;
}

void PlacementController::reportMinSizeIfChanged(ViewId id)
{
    if (!m_compositor || !m_runtime || !m_liveViews.contains(id.raw) || m_tileHolders.contains(id.raw)) {
        return;
    }
    const QSize minSize = effectiveMinSizeForView(id);
    if (const auto it = m_reportedMinSizes.constFind(id.raw); it != m_reportedMinSizes.constEnd() && *it == minSize) {
        return;
    }
    auto* const tiling = m_runtime->tilingService();
    const QString canonicalId = canonicalIdForView(id);
    if (!tiling || canonicalId.isEmpty()) {
        return;
    }
    m_reportedMinSizes.insert(id.raw, minSize);
    if (const ViewHot* const vh = m_compositor->views().hot(m_compositor->shownTabFor(id));
        vh && vh->interactiveMoving) {
        // The scrolling engine does not tell that the last column got another width.
        m_moveStart.missedTile = true;
    }
    // Every engine that tracks the window takes it (a tiled or scrolling slot, or a float
    // that keeps the minimum for its return) and relayouts only when its own value changed.
    tiling->windowMinSizeUpdated(canonicalId, minSize.width(), minSize.height());
}

void PlacementController::recordEngineMoveTargets(const std::vector<LayoutTransactionTarget>& targets)
{
    for (const LayoutTransactionTarget& target : targets) {
        const ViewId shown = m_compositor->shownTabFor(target.view);
        const std::uint64_t moved = shown.raw;
        // A scrolled column can lie over another output, and it stays on the output of its strip.
        const OutputId ofTile = m_compositor->tileOutput(shown, target.output);
        const QString dest = ofTile.isValid() ? screenIdForOutput(ofTile) : screenIdAtRect(target.targetGeometry);
        if (!dest.isEmpty() && dest != m_viewLastScreen.value(moved)) {
            m_pendingEngineScreen.insert(moved, dest);
        } else {
            m_pendingEngineScreen.remove(moved);
        }
    }
}

QString PlacementController::takePendingEngineScreen(ViewId id, const QString& currentScreen,
                                                     const QHash<std::uint64_t, std::uint64_t>* extraHolders)
{
    const QString own = m_pendingEngineScreen.take(id.raw);
    if (!own.isEmpty() && own == currentScreen) {
        return own;
    }
    if (!m_compositor || currentScreen.isEmpty()) {
        return own;
    }
    const auto matchPeer = [&](ViewId peer) -> QString {
        if (!peer.isValid() || peer == id) {
            return {};
        }
        const auto it = m_pendingEngineScreen.find(peer.raw);
        if (it == m_pendingEngineScreen.end() || *it != currentScreen) {
            return {};
        }
        const QString dest = *it;
        if (!m_compositor->layoutTransactions().entryFor(peer)) {
            m_pendingEngineScreen.erase(it);
        }
        return dest;
    };
    if (const ViewHot* const vh = m_compositor->views().hot(id)) {
        if (const TabGroupCold* const group = m_compositor->tabGroups().cold(vh->tabGroup)) {
            for (const ViewId member : group->views) {
                if (const QString dest = matchPeer(member); !dest.isEmpty()) {
                    return dest;
                }
            }
        }
    }
    const auto searchHolders = [&](const QHash<std::uint64_t, std::uint64_t>& holders) -> QString {
        const std::uint64_t priorHolderRaw = holders.value(id.raw, id.raw);
        if (const QString dest = matchPeer(ViewId{priorHolderRaw}); !dest.isEmpty()) {
            return dest;
        }
        for (auto it = holders.cbegin(); it != holders.cend(); ++it) {
            if (it.value() == priorHolderRaw) {
                if (const QString dest = matchPeer(ViewId{it.key()}); !dest.isEmpty()) {
                    return dest;
                }
            }
        }
        return {};
    };
    // Before onTabGroupsChanged runs (e.g. during removeViewFromTabGroup() or 2-tab dissolution), m_tileHolders still
    // records the prior group membership.
    if (const QString dest = searchHolders(m_tileHolders); !dest.isEmpty()) {
        return dest;
    }
    if (extraHolders) {
        if (const QString dest = searchHolders(*extraHolders); !dest.isEmpty()) {
            return dest;
        }
    }
    return own;
}

RectI PlacementController::restatedFrame(ViewId view, const RectI& frame, OutputId output) const
{
    const OutputHot* const hot = m_compositor->isViewMaximized(view) ? m_compositor->outputs().hot(output) : nullptr;
    return hot && !hot->workArea().isEmpty() ? hot->workArea() : frame;
}

void PlacementController::applyWindowGeometries(const PhosphorProtocol::WindowGeometryList& geometries,
                                                FrameCause cause)
{
    if (!m_compositor || geometries.isEmpty()) {
        return;
    }
    std::vector<LayoutTransactionTarget> targets;
    targets.reserve(static_cast<std::size_t>(geometries.size()));
    for (const auto& entry : geometries) {
        if (!entry.validationError().isEmpty() || entry.width <= 0 || entry.height <= 0) {
            continue;
        }
        const ViewId vid = resolveViewByWindowId(entry.windowId);
        if (!vid.isValid()) {
            continue;
        }
        const RectI frame{entry.x, entry.y, entry.width, entry.height};
        RectI shownFrame = frame;
        // The engine names the first tab of a group, and the tab that shows gets the place.
        const ViewId shown = m_compositor->shownTabFor(vid);
        const ViewHot* const vh = m_compositor->views().hot(shown);
        const OutputId named = outputIdForScreenId(entry.screenId);
        if (cause == FrameCause::Reapply) {
            if (!vh || !vh->mapped || vh->minimized || vh->interactiveMoving || vh->interactiveResizing
                || m_compositor->isViewFullscreen(shown) || !m_compositor->isViewVisibleOnActiveWorkspace(shown)) {
                continue;
            }
            const QString liveScreen = screenIdForView(shown);
            if (enginePlaceFor(shown).isTiling()) {
                continue;
            }
            if (!entry.screenId.isEmpty()
                && (liveScreen.isEmpty()
                    || !PhosphorIdentity::VirtualScreenId::samePhysical(liveScreen, entry.screenId))) {
                continue;
            }
        }
        if (cause != FrameCause::Place && vh) {
            // An entry without a zone names no screen, and its frame tells the output.
            const OutputId framed = cause == FrameCause::Restate ? m_compositor->outputForFrame(frame) : vh->output;
            shownFrame = restatedFrame(shown, frame, named.isValid() ? named : framed);
        }
        OutputId output = named;
        if (vh && m_compositor->isViewFullscreen(shown) && vh->fullscreenHomeOutput.isValid()
            && m_compositor->outputForFrame(frame) == vh->fullscreenHomeOutput) {
            // The client chose another output for fullscreen, and the place is still where it was.
            if (const OutputHot* const chosen = m_compositor->outputs().hot(vh->output)) {
                shownFrame = chosen->logicalGeometry;
                output = vh->output;
            }
        }
        updateZoneFrame(vid, frame);
        targets.push_back(LayoutTransactionTarget{
            .view = vid,
            .targetGeometry = m_compositor->frameToContentGeometry(vid, shownFrame),
            .resizing = false,
            .placeFrame = frame,
            .output = output,
        });
    }
    if (!targets.empty()) {
        recordEngineMoveTargets(targets);
        (void)m_compositor->beginLayoutTransaction(targets);
    }
}

void PlacementController::restoreFreeSize(ViewId id, int width, int height)
{
    // The position and the pointer belong to the tab that the user sees.
    const ViewId vid = m_compositor ? m_compositor->shownTabFor(id) : id;
    const bool opening = m_openingView == id;
    const ViewHot* const vh = m_compositor ? m_compositor->views().hot(vid) : nullptr;
    if (!vh || width <= 0 || height <= 0 || vh->minimized || m_compositor->isViewMaximized(vid)
        || m_compositor->isViewFullscreen(vid)) {
        return;
    }
    const RectI frame = m_compositor->viewFrameGeometry(vid);
    RectI next{frame.x, frame.y, width, height};
    if (opening) {
        // A new window keeps its center, because its first position was for the larger size.
        next.x = frame.x + (frame.width - width) / 2;
        next.y = frame.y + (frame.height - height) / 2;
    } else {
        // A window that the user drops keeps its top left corner. When the smaller frame no longer
        // reaches the pointer, it moves sideways, so that the pointer holds the same part of it.
        const double px = m_compositor->input().pointerX();
        const double py = m_compositor->input().pointerY();
        if (frame.contains(static_cast<std::int32_t>(px), static_cast<std::int32_t>(py)) && frame.width > 0
            && px >= static_cast<double>(frame.x) + width) {
            const double hold = (px - frame.x) / frame.width;
            next.x = static_cast<std::int32_t>(std::lround(px - hold * width));
        }
    }
    updateZoneFrame(vid, next);
    if (ViewHot* const free = m_compositor->views().hot(vid)) {
        free->hasTileGeometry = false;
    }
    RectI content = m_compositor->frameToContentGeometry(vid, next);
    if (opening) {
        if (const OutputHot* const oh = m_compositor->outputs().hot(vh->output)) {
            const RectI inside = m_compositor->clampContentGeometryToUsableArea(vid, content, oh->workArea());
            content.x = inside.x;
            content.y = inside.y;
        }
    }
    // The engine gave a size and knows no destination, so a change of the output is not recorded as its own.
    const LayoutTransactionTarget target{vid, content, /*resizing=*/false};
    (void)m_compositor->beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1));
}

void PlacementController::noteReleasedTiles(const QStringList& windowIds, const QString& engineId)
{
    const auto* const windows = m_running && m_compositor ? m_runtime->windowTracker()->service() : nullptr;
    if (!windows) {
        return;
    }
    for (const QString& windowId : windowIds) {
        const ViewId vid = resolveViewByWindowId(windowId);
        const ViewHot* const vh = m_compositor->views().hot(vid);
        if (!vh) {
            continue;
        }
        const auto record = windows->placementStore().peekExact(canonicalIdForView(vid));
        // The engine has no record of a float that it refused.
        if (isRefusedFloat(vid) || (record && record->slotFor(engineId).isUserFloat())) {
            continue;
        }
        if (vh->floating && isFloatOfUserInTiling(vid)) {
            continue; // The next tiling mode has the screen already, and floats the window as the user left it there.
        }
        m_releasedTiles.insert(vid.raw);
        // The float can come before this message.
        if (vh->floating) {
            markFloatWithoutChoice(vid);
        }
    }
    queueZoneFrames();
}

void PlacementController::markFloatWithoutChoice(ViewId vid)
{
    const auto mark = [this](ViewId tab) {
        if (ViewHot* const vh = m_compositor->views().hot(tab)) {
            vh->floatsWithoutChoice = true;
        }
    };
    const ViewHot* const vh = m_compositor->views().hot(vid);
    if (const TabGroupCold* const group = vh ? m_compositor->tabGroups().cold(vh->tabGroup) : nullptr) {
        std::for_each(group->views.begin(), group->views.end(), mark);
    } else {
        mark(vid);
    }
}

bool PlacementController::isFloatOfUserInTiling(ViewId id) const
{
    // Asked while a mode changes. The engine that lets the screen go can still name it as its own, so the layout tells
    // which engine has the window.
    const WorkspaceId workspace = workspaceOfGroup(id);
    const WorkspaceLayoutMode mode =
        workspace.isValid() ? runningLayoutMode(workspace, engineScreenForView(id)) : WorkspaceLayoutMode::Default;
    if (!isTilingMode(mode)) {
        return false;
    }
    const QString windowId = engineWindowIdForView(id);
    const PhosphorEngine::PlacementEngineBase* const owner =
        mode == WorkspaceLayoutMode::Scroll ? m_runtime->scrollEngine() : m_runtime->autotileEngine();
    const auto record = m_runtime->windowTracker()->service()->placementStore().peekExact(windowId);
    return owner && record && record->slotFor(owner->engineId()).isUserFloat();
}

void PlacementController::applyEngineFloatingState(ViewId vid, bool isFloating)
{
    if (!m_compositor || !vid.isValid()) {
        return;
    }
    const ViewHot* const vh = m_compositor->views().hot(vid);
    if (!vh) {
        return;
    }
    if (!isFloating && vh->floating && m_compositor->isEffectiveDialog(vh->toplevel)) {
        // Modal and transient dialogs stay floating until their dialog role clears.
        return;
    }
    if (!isFloating && m_crossingFloat.isValid() && m_compositor->shownTabFor(vid) == m_crossingFloat) {
        return;
    }
    if (!isFloating && vh->floating && isRefusedFloat(tileHolderFor(vid))) {
        return; // The engine does not know this float yet, so it does not end it.
    }
    if (const WantedFloat* const wanted = wantedFloatNow(tileHolderFor(vid));
        !vh->floating && wanted && !wanted->isFloating) {
        if (isFloating) {
            return; // It does not know of the end of its float either. reportRefusedFloat() tells it.
        }
        if (isFloatEndTaken(tileHolderFor(vid))) {
            dropRefusedFloatInView(tileHolderFor(vid)); // The next float is a new one.
        }
    }
    const ViewHot* const shown = m_compositor->views().hot(m_compositor->shownTabFor(vid));
    if (const auto* const windows = m_runtime ? m_runtime->windowTracker() : nullptr; isFloating && !vh->floating
        && shown && shown->minimized && windows && windows->service()
        && windows->service()->isSuspensionFloat(engineWindowIdForView(vid))) {
        // The engine keeps a minimized window out of the layout as a float. For the user and for a saved session, the
        // window does not float.
        if (m_tilingHandler) {
            m_tilingHandler->clearWindowTiledAllScreens(engineWindowIdForView(vid));
            syncTiledStates();
        }
        return;
    }
    const QScopedValueRollback<bool> guard(m_applyingEngineFloat, true);
    // The tabs of a group float together, so none of them reports this change back to the engine.
    const auto mark = [&](ViewId tab) {
        if (isFloating) {
            m_floatingViews.insert(tab.raw);
        } else {
            m_floatingViews.remove(tab.raw);
        }
    };
    mark(vid);
    if (const TabGroupCold* const group = m_compositor->tabGroups().cold(vh->tabGroup)) {
        std::for_each(group->views.begin(), group->views.end(), mark);
    }
    if (isFloating && m_tilingHandler) {
        m_tilingHandler->clearWindowTiledAllScreens(engineWindowIdForView(vid));
        syncTiledStates();
    }
    if (vh->floating == isFloating) {
        return;
    }
    // On a screen that tiles, a drop out of the layout is a float that the user makes.
    const bool isDropWithoutZone = m_isDropEnding && !isManagedScreen(engineScreenForView(vid));
    if (isFloating && (m_releasedTiles.remove(vid.raw) || isDropWithoutZone) && !enginePlaceFor(vid).isTiling()
        && !isFloatOfUserInTiling(vid)) {
        markFloatWithoutChoice(vid);
    }
    (void)m_compositor->setViewFloating(vid, isFloating);
    if (!isFloating) {
        return;
    }
    giveFloatItsFrame(vid);
}

WorkspaceId PlacementController::workspaceOfGroup(ViewId id) const
{
    const ViewId shown = m_compositor->shownTabFor(id);
    const ViewHot* const vh = m_compositor->views().hot(shown);
    if (!vh) {
        return {};
    }
    const WorkspaceId active = m_compositor->activeWorkspaceForOutput(vh->output);
    return m_compositor->isViewOnWorkspace(shown, active) ? active : vh->workspace;
}

WorkspaceLayoutMode PlacementController::layoutModeOfGroup(ViewId id) const
{
    const WorkspaceId workspace = workspaceOfGroup(id);
    return workspace.isValid() ? cachedLayoutMode(workspace, engineScreenForView(id)) : WorkspaceLayoutMode::Default;
}

void PlacementController::holdRefusedFloat(ViewId id, bool isFloating, bool isForAll)
{
    const ViewId shown = m_compositor->shownTabFor(id);
    const ViewHot* const vh = m_compositor->views().hot(id);
    if (!vh || m_compositor->isEffectiveDialog(vh->toplevel)) {
        return;
    }
    const WorkspaceLayoutMode mode = layoutModeOfGroup(id);
    std::vector<WantedFloat> wanted{{workspaceOfGroup(id), mode, isFloating}};
    if (isForAll && !m_compositor->isViewOnWorkspace(shown, m_compositor->activeWorkspaceForOutput(vh->output))) {
        const QString screenId = engineScreenForView(id);
        for (const WorkspaceId workspace : m_compositor->viewWorkspaces(shown)) {
            const WorkspaceLayoutMode other = cachedLayoutMode(workspace, screenId);
            // Snapping has its own float.
            if (workspace != wanted.front().workspace && isTilingMode(other) == isTilingMode(mode)) {
                wanted.push_back({workspace, other, isFloating});
            }
        }
    }
    RefusedFloat& refused = m_refusedFloats[id.raw];
    for (const WantedFloat& each : wanted) {
        std::erase_if(refused.wanted, [&](const WantedFloat& before) {
            return before.workspace == each.workspace && haveSameEngine(before.mode, each.mode);
        });
        refused.wanted.push_back(each);
    }
    refused.waits = false;
}

void PlacementController::holdUnknownFloat(ViewId id)
{
    auto* const windows = m_compositor && m_runtime ? m_runtime->windowTracker() : nullptr;
    const ViewHot* const vh = windows ? m_compositor->views().hot(id) : nullptr;
    if (vh && vh->floating && !vh->floatsWithoutChoice && !m_tileHolders.contains(id.raw)
        && isTilingMode(layoutModeOfGroup(id)) && !windows->isWindowFloating(engineWindowIdForView(id))) {
        holdRefusedFloat(id, /*isFloating=*/true, /*isForAll=*/false);
    }
}

void PlacementController::dropRefusedFloatInView(ViewId id)
{
    const auto refused = m_refusedFloats.find(id.raw);
    if (refused == m_refusedFloats.end()) {
        return;
    }
    const WorkspaceId workspace = workspaceOfGroup(id);
    std::erase_if(refused->wanted, [&](const WantedFloat& wanted) {
        return wanted.workspace == workspace && countsNow(id, wanted);
    });
    if (refused->wanted.empty()) {
        m_refusedFloats.erase(refused);
    }
}

bool PlacementController::countsNow(ViewId id, const WantedFloat& wanted) const
{
    const WorkspaceLayoutMode mode = layoutModeOfGroup(id);
    if (haveSameEngine(wanted.mode, mode) || (!isTilingMode(wanted.mode) && wanted.mode != WorkspaceLayoutMode::Snap)) {
        return true;
    }
    if (!isTilingMode(mode)) {
        return mode != WorkspaceLayoutMode::Snap;
    }
    if (wanted.mode != WorkspaceLayoutMode::Snap) {
        return false;
    }
    // Only a tiling mode that knows nothing of the window starts from snapping.
    const auto record = m_runtime->windowTracker()->service()->placementStore().peekExact(engineWindowIdForView(id));
    const PhosphorEngine::PlacementEngineBase* const owner =
        mode == WorkspaceLayoutMode::Scroll ? m_runtime->scrollEngine() : m_runtime->autotileEngine();
    const PhosphorEngine::EngineSlot slot =
        record && owner ? record->slotFor(owner->engineId()) : PhosphorEngine::EngineSlot{};
    return slot.placeByContext.isEmpty()
        && (slot.state.isEmpty() || slot.state == PhosphorEngine::WindowPlacement::stateReleased());
}

const PlacementController::WantedFloat* PlacementController::wantedFloatNow(ViewId id) const
{
    const auto refused = m_refusedFloats.constFind(id.raw);
    if (refused == m_refusedFloats.cend()) {
        return nullptr;
    }
    const WorkspaceId workspace = workspaceOfGroup(id);
    const WorkspaceLayoutMode mode = layoutModeOfGroup(id);
    const WantedFloat* found = nullptr;
    for (const WantedFloat& wanted : refused->wanted) {
        // The choice in the mode that runs counts before the one to start from.
        if (wanted.workspace == workspace && countsNow(id, wanted) && (!found || haveSameEngine(wanted.mode, mode))) {
            found = &wanted;
        }
    }
    return found;
}

bool PlacementController::isRefusedElsewhere(ViewId id) const
{
    const auto refused = m_refusedFloats.constFind(id.raw);
    const ViewId shown = m_compositor->shownTabFor(id);
    const WorkspaceId here = workspaceOfGroup(id);
    return refused != m_refusedFloats.cend()
        && std::ranges::none_of(refused->wanted,
                                [&](const WantedFloat& wanted) {
                                    return wanted.workspace == here;
                                })
        && std::ranges::any_of(refused->wanted, [&](const WantedFloat& wanted) {
               return m_compositor->workspaces().alive(wanted.workspace)
                   && m_compositor->isViewOnWorkspace(shown, wanted.workspace);
           });
}

bool PlacementController::isOnSeveralWorkspaces(ViewId id) const
{
    const ViewId shown = m_compositor->shownTabFor(id);
    const ViewHot* const vh = m_compositor->views().hot(shown);
    return vh
        && std::ranges::count_if(m_compositor->workspacesForOutput(vh->output),
                                 [&](WorkspaceId workspace) {
                                     return m_compositor->isViewOnWorkspace(shown, workspace);
                                 })
        > 1;
}

void PlacementController::takeFloatOfWorkspace(ViewId id)
{
    auto* const windows = m_compositor && m_runtime ? m_runtime->windowTracker() : nullptr;
    const ViewHot* const vh = windows ? m_compositor->views().hot(id) : nullptr;
    const ViewId shown = m_compositor ? m_compositor->shownTabFor(id) : id;
    const ViewHot* const shownHot = vh ? m_compositor->views().hot(shown) : nullptr;
    if (!shownHot || m_tileHolders.contains(id.raw) || !m_compositor->isViewVisibleOnActiveWorkspace(shown)
        || !isOnSeveralWorkspaces(id)) {
        return;
    }
    if (shownHot->minimized || m_compositor->isViewFullscreen(shown)) {
        m_floatsOfBefore.insert(id.raw); // The window takes the float of this workspace when it leaves the state.
        return;
    }
    m_floatsOfBefore.remove(id.raw);
    const QString windowId = engineWindowIdForView(id);
    const bool isFloating = windows->isWindowFloating(windowId);
    if (isFloating == vh->floating) {
        return;
    }
    if (isFloating) {
        if (!windows->service()->isSuspensionFloat(windowId)) {
            applyEngineFloatingState(id, /*isFloating=*/true);
            takeChoiceOfEngine(id);
        }
        return;
    }
    if (windows->getZoneForWindow(windowId).isEmpty() && layoutModeOfGroup(id) == WorkspaceLayoutMode::Snap) {
        takeZoneOfRecord(id);
    }
    if (enginePlaceFor(id).isHeld || !windows->getZoneForWindow(windowId).isEmpty()) {
        applyEngineFloatingState(id, /*isFloating=*/false);
        if (!enginePlaceFor(id).isTiling()) {
            giveKeptZoneItsFrame(id);
        }
    }
}

void PlacementController::endFloatInZone(ViewId id)
{
    auto* const windows = m_compositor && m_runtime ? m_runtime->windowTracker() : nullptr;
    const ViewHot* const vh = windows ? m_compositor->views().hot(id) : nullptr;
    const ViewId shown = m_compositor ? m_compositor->shownTabFor(id) : id;
    const ViewHot* const shownHot = vh ? m_compositor->views().hot(shown) : nullptr;
    const auto refused = m_refusedFloats.constFind(tileHolderFor(id).raw);
    if (!shownHot || !vh->floating || (refused != m_refusedFloats.cend() && !refused->waits)) {
        return; // The engine still has to hear of the last choice of the user.
    }
    if (isOnSeveralWorkspaces(id)
        && !m_compositor->isViewOnWorkspace(shown, m_compositor->activeWorkspaceForOutput(shownHot->output))) {
        return; // The zone is that of a workspace that does not show.
    }
    const QString windowId = engineWindowIdForView(id);
    if (!windows->isWindowFloating(windowId) && !windows->getZoneForWindow(windowId).isEmpty()) {
        applyEngineFloatingState(id, /*isFloating=*/false);
    }
}

void PlacementController::endFloatOfBefore(ViewId member)
{
    auto* const windows = m_compositor && m_runtime ? m_runtime->windowTracker() : nullptr;
    const ViewId id = tileHolderFor(member);
    const ViewHot* const vh = windows ? m_compositor->views().hot(id) : nullptr;
    const ViewHot* const shown = vh ? m_compositor->views().hot(m_compositor->shownTabFor(id)) : nullptr;
    if (!shown || shown->minimized || m_compositor->isViewFullscreen(m_compositor->shownTabFor(id))
        || !m_floatsOfBefore.contains(id.raw)) {
        return;
    }
    takeFloatOfWorkspace(id);
    m_floatsOfBefore.remove(id.raw);
    // The engine still counts the minimized window as a float. The place that it keeps is the one of this workspace.
    if (const ViewHot* const live = m_compositor->views().hot(id); live && live->floating && !isRefusedFloat(id)
        && windows->service()->isSuspensionFloat(engineWindowIdForView(id))) {
        applyEngineFloatingState(id, /*isFloating=*/false);
    }
}

void PlacementController::takeChoiceOfEngine(ViewId id)
{
    auto* const windows = m_compositor && m_runtime ? m_runtime->windowTracker() : nullptr;
    const ViewHot* const vh = windows ? m_compositor->views().hot(id) : nullptr;
    const auto* const snapping = windows ? windows->snapEngine() : nullptr;
    const QString windowId = vh ? engineWindowIdForView(id) : QString();
    if (snapping && vh->floating && !vh->floatsWithoutChoice && !m_compositor->isEffectiveDialog(vh->toplevel)
        && layoutModeOfGroup(id) == WorkspaceLayoutMode::Snap && !isRefusedFloat(id)
        && windows->isWindowFloating(windowId) && !windows->service()->isSuspensionFloat(windowId)
        && !snapping->isUserFloat(windowId)) {
        markFloatWithoutChoice(id);
    }
}

void PlacementController::handleViewFloatChosen(ViewId id, bool isFloating)
{
    auto* const windows = m_compositor && m_runtime ? m_runtime->windowTracker() : nullptr;
    const ViewId holder = tileHolderFor(id);
    const ViewHot* const vh = windows ? m_compositor->views().hot(holder) : nullptr;
    if (m_applyingEngineFloat || !vh || !m_liveViews.contains(holder.raw)
        || m_compositor->isEffectiveDialog(vh->toplevel)) {
        return;
    }
    const QString windowId = engineWindowIdForView(holder);
    const auto* const snapping = windows->snapEngine();
    const bool isMarked = !isFloating || layoutModeOfGroup(holder) != WorkspaceLayoutMode::Snap || !snapping
        || snapping->isUserFloat(windowId);
    if (isMarked && !m_refusedFloats.contains(holder.raw) && windows->isWindowFloating(windowId) == isFloating
        && m_compositor->isViewVisibleOnActiveWorkspace(m_compositor->shownTabFor(holder))) {
        return; // The engine knows it already.
    }
    // The other workspaces of a hidden window can have another state than the one that showed last.
    reportChoice(holder, isFloating, /*isForAll=*/true);
}

bool PlacementController::setWindowFloating(ViewId id, bool floating)
{
    if (!m_compositor || !id.isValid() || !m_compositor->views().alive(id)) {
        return false;
    }
    if (m_running && m_runtime && m_runtime->windowTracker()) {
        const QString canonicalId = engineWindowIdForView(id);
        if (!canonicalId.isEmpty()) {
            const ViewId floatHolder = tileHolderFor(id);
            const bool hasPendingOutputMove = m_pendingOutputMoves.contains(floatHolder.raw);
            const QScopedValueRollback<ViewId> floatToggleGuard(
                m_floatTogglePendingMoveHolder, hasPendingOutputMove ? floatHolder : m_floatTogglePendingMoveHolder);
            m_runtime->windowTracker()->setWindowFloating(canonicalId, floating);
            // Keep compositor view state in sync even if the screen is unmanaged by a tiling engine.
            (void)m_compositor->setViewFloating(id, floating);
            return true;
        }
    }
    return false;
}

void PlacementController::reportChoice(ViewId id, bool isFloating, bool isForAll)
{
    auto* const windows = m_runtime->windowTracker();
    const QString windowId = engineWindowIdForView(id);
    const QPointer<PlacementController> self(this);
    if (m_compositor->isViewVisibleOnActiveWorkspace(m_compositor->shownTabFor(id))) {
        dropRefusedFloatInView(id); // This choice takes its place, so the answer of the engine counts.
    }
    const ViewId floatHolder = tileHolderFor(id);
    const bool hasPendingOutputMove = m_pendingOutputMoves.contains(floatHolder.raw);
    const QScopedValueRollback<ViewId> floatToggleGuard(
        m_floatTogglePendingMoveHolder, hasPendingOutputMove ? floatHolder : m_floatTogglePendingMoveHolder);
    windows->setWindowFloating(windowId, isFloating);
    if (!self || !m_running || !m_compositor) {
        return;
    }
    const ViewHot* const vh = m_compositor->views().hot(id);
    const bool isTaken = m_compositor->isViewVisibleOnActiveWorkspace(m_compositor->shownTabFor(id))
        && windows->isWindowFloating(windowId) == isFloating && !(isFloating && enginePlaceFor(id).isHeld);
    if (vh && vh->floating == isFloating && !isTaken) {
        holdRefusedFloat(id, isFloating, isForAll);
        if (!isFloating && isTilingMode(layoutModeOfGroup(id)) && windows->isWindowFloating(windowId)) {
            queueRefusedFloatsInView(); // Without room for a tile, the window floats again.
        }
    } else {
        dropRefusedFloatInView(id);
    }
}

bool PlacementController::isFloatEndTaken(ViewId id) const
{
    // A tiling engine that gets the window later floats it again from its record.
    return m_compositor->isViewVisibleOnActiveWorkspace(m_compositor->shownTabFor(id))
        && !m_runtime->windowTracker()->isWindowFloating(engineWindowIdForView(id))
        && (enginePlaceFor(id).isHeld || !isTilingMode(layoutModeOfGroup(id)));
}

bool PlacementController::isRefusedFloat(ViewId id) const
{
    const WantedFloat* const wanted = wantedFloatNow(id);
    return wanted && wanted->isFloating;
}

void PlacementController::takeZoneOfRecord(ViewId id)
{
    auto* const windows = m_runtime->windowTracker();
    const QString windowId = engineWindowIdForView(id);
    const auto record = windows->service()->placementStore().peekExact(windowId);
    const int desktop = static_cast<int>(m_compositor->workspacePosition(workspaceOfGroup(id)));
    const QString screenId = engineScreenForView(id);
    if (!windows->snapEngine() || !record || record->screenId != screenId
        || !windows->getZoneForWindow(windowId).isEmpty()) {
        return;
    }
    const PhosphorEngine::EngineSlot slot = record->slotFor(PhosphorEngine::WindowPlacement::snapEngineId());
    QStringList zones = slot.zonesByDesktop.value(desktop);
    if (zones.isEmpty() && record->virtualDesktop == desktop
        && slot.state == PhosphorEngine::WindowPlacement::stateSnapped()) {
        zones = slot.zoneIds;
    }
    if (!zones.isEmpty()) {
        windows->snapEngine()->commitMultiZoneSnap(windowId, zones, screenId, PhosphorEngine::SnapIntent::AutoReplaced,
                                                   desktop);
    }
}

void PlacementController::reportRefusedFloat(ViewId id)
{
    auto* const windows = m_compositor && m_runtime ? m_runtime->windowTracker() : nullptr;
    if (!windows) {
        return;
    }
    if (m_tileHolders.contains(id.raw)) {
        return; // The first tab reports for the group.
    }
    const QString windowId = engineWindowIdForView(id);
    if (m_refusedFloats.contains(id.raw)) {
        const ViewHot* const shown = m_compositor->views().hot(m_compositor->shownTabFor(id));
        if (shown && shown->minimized && m_refusedFloats[id.raw].waits) {
            return; // The window takes the choice of this workspace when it leaves the state.
        }
        if (isRefusedElsewhere(id)) {
            m_refusedFloats[id.raw].waits = true;
            takeFloatOfWorkspace(id);
            return;
        }
        RefusedFloat& refused = m_refusedFloats[id.raw];
        const WorkspaceId here = workspaceOfGroup(id);
        if (std::ranges::none_of(refused.wanted, [&](const WantedFloat& wanted) {
                return wanted.workspace == here;
            })) {
            // The window moved. It keeps the float, unless it showed with another state since.
            if (refused.waits) {
                m_refusedFloats.remove(id.raw);
                return;
            }
            const ViewHot* const vh = m_compositor->views().hot(id);
            const auto isOfNow = [vh](const WantedFloat& wanted) {
                return vh && wanted.isFloating == vh->floating;
            };
            const WorkspaceLayoutMode mode = layoutModeOfGroup(id);
            const auto last = std::ranges::find_if(refused.wanted.rbegin(), refused.wanted.rend(), isOfNow);
            const auto same = std::ranges::find_if(refused.wanted, [&](const WantedFloat& wanted) {
                return isOfNow(wanted) && haveSameEngine(wanted.mode, mode);
            });
            if (last == refused.wanted.rend()) {
                m_refusedFloats.remove(id.raw);
                return;
            }
            WantedFloat moved = same != refused.wanted.end() ? *same : *last;
            moved.workspace = here;
            refused.wanted = {moved};
        }
        const bool hasWaited = std::exchange(refused.waits, false);
        const WantedFloat* const now = wantedFloatNow(id);
        if (!now) {
            // The workspace runs another mode, which has its own state. The choice waits for its mode.
            refused.waits = true;
            if (hasWaited) {
                takeFloatOfWorkspace(id);
            } else if (const ViewHot* const vh = m_compositor->views().hot(id); vh && vh->floating
                       && layoutModeOfGroup(id) == WorkspaceLayoutMode::Snap && !windows->isWindowFloating(windowId)) {
                applyEngineFloatingState(id, /*isFloating=*/false);
                takeZoneOfRecord(id);
            }
            return;
        }
        const WantedFloat wanted = *now;
        if (hasWaited) {
            applyEngineFloatingState(id, wanted.isFloating);
        }
        const auto isAsWanted = [&](const ViewHot* vh) {
            return vh && vh->floating == wanted.isFloating && !(vh->floating && vh->floatsWithoutChoice);
        };
        if (!isAsWanted(m_compositor->views().hot(id))) {
            dropRefusedFloatInView(id); // For example, it is a tab of a group with a tile now.
        } else if (m_compositor->isViewVisibleOnActiveWorkspace(m_compositor->shownTabFor(id))) {
            // This call can cause another change of the window.
            RefusedFloat before = m_refusedFloats.take(id.raw);
            if (wanted.isFloating || windows->isWindowFloating(windowId)) {
                const ViewId floatHolder = tileHolderFor(id);
                const ViewId guardHolder =
                    m_pendingOutputMoves.contains(floatHolder.raw) ? floatHolder : m_floatTogglePendingMoveHolder;
                const QScopedValueRollback<ViewId> floatGuard(m_floatTogglePendingMoveHolder, guardHolder);
                windows->setWindowFloating(windowId, wanted.isFloating);
            }
            const WorkspaceLayoutMode mode = layoutModeOfGroup(id);
            if (!isAsWanted(m_compositor->views().hot(id)) || m_refusedFloats.contains(id.raw)) {
                // Another choice counts here now. Those for the other workspaces and modes still wait.
                std::erase_if(before.wanted, [&](const WantedFloat& each) {
                    const auto newer = m_refusedFloats.constFind(id.raw);
                    return (each.workspace == here && haveSameEngine(each.mode, mode))
                        || (newer != m_refusedFloats.cend()
                            && std::ranges::any_of(newer->wanted, [&](const WantedFloat& next) {
                                   return next.workspace == each.workspace && haveSameEngine(next.mode, each.mode);
                               }));
                });
                if (!before.wanted.empty() && m_liveViews.contains(id.raw)) {
                    const bool isNew = !m_refusedFloats.contains(id.raw);
                    RefusedFloat& kept = m_refusedFloats[id.raw];
                    kept.wanted.insert(kept.wanted.end(), before.wanted.cbegin(), before.wanted.cend());
                    kept.waits = kept.waits || isNew;
                }
                return;
            }
            const bool isFloatOfEngine = windows->isWindowFloating(windowId);
            // For example, the workspace has all its tiles. The view and the engine must agree. Snapping refuses the
            // end of a float without a zone, and that window stays where it is.
            const bool isEndRefused = !wanted.isFloating && isFloatOfEngine && isTilingMode(mode)
                && !windows->service()->isSuspensionFloat(windowId);
            const bool isTaken =
                wanted.isFloating ? isFloatOfEngine && !enginePlaceFor(id).isHeld : isFloatEndTaken(id);
            if (isEndRefused) {
                applyEngineFloatingState(id, /*isFloating=*/true);
            }
            if (isTaken || isEndRefused) {
                // The other workspaces and the other modes hear of their choice when they show. Snapping hears of its
                // own float too, also after a tiling mode started from it.
                std::erase_if(before.wanted, [&](const WantedFloat& each) {
                    return each.workspace == here
                        && (haveSameEngine(each.mode, mode)
                            || (!isTilingMode(each.mode) && each.mode != WorkspaceLayoutMode::Snap));
                });
                before.waits = true;
            }
            // Otherwise the engine refuses the choice until it knows that the workspace of the window shows. The
            // workspace can also be off now.
            if (!before.wanted.empty()) {
                m_refusedFloats.insert(id.raw, before);
            }
        }
    } else if (windows->service()->isSuspensionFloat(windowId) || enginePlaceFor(id).isTiling()) {
        // A window on every workspace can have a zone on this one and float on another one. That float is no news.
        reportFloat(id);
    }
}

void PlacementController::queueRefusedFloatsInView()
{
    // Snapping gives the zones back after this message, and that would end a float that it heard of before.
    m_reportsFloatsInView = true;
    queueZoneFrames();
}

void PlacementController::reportRefusedFloatsInView()
{
    const QSet<std::uint64_t> views = m_liveViews;
    for (const std::uint64_t raw : views) {
        const ViewId id{raw};
        if (m_refusedFloats.contains(raw)
            && m_compositor->isViewVisibleOnActiveWorkspace(m_compositor->shownTabFor(id))) {
            reportRefusedFloat(id);
        }
    }
}

void PlacementController::queueHiddenLayoutsOf(ViewId id)
{
    auto* const engine = m_compositor && m_runtime ? m_runtime->autotileEngine() : nullptr;
    const QString screenId = engine ? engineScreenForView(id) : QString();
    if (screenId.isEmpty()) {
        return;
    }
    // The engine leaves out the workspace in view.
    const ViewHot* const vh = m_compositor->views().hot(id);
    for (const WorkspaceId workspace :
         vh && vh->sticky ? m_compositor->workspacesForOutput(vh->output) : m_compositor->viewWorkspaces(id)) {
        if (const std::uint32_t desktop = m_compositor->workspacePosition(workspace); desktop > 0) {
            engine->queueHiddenLayout(screenId, static_cast<int>(desktop));
        }
    }
}

void PlacementController::queueSkippedHiddenLayouts()
{
    if (!m_compositor) {
        return;
    }
    const QSet<std::uint64_t> skipped = m_skippedHiddenTiles;
    for (const std::uint64_t raw : skipped) {
        if (!m_compositor->isViewVisibleOnActiveWorkspace(ViewId{raw})) {
            m_skippedHiddenTiles.remove(raw);
            queueHiddenLayoutsOf(ViewId{raw});
        }
    }
}

void PlacementController::applyHiddenTiles(const PhosphorProtocol::TileRequestList& requests)
{
    if (!m_running || !m_compositor) {
        return;
    }
    std::vector<LayoutTransactionTarget> targets;
    targets.reserve(static_cast<std::size_t>(requests.size()));
    for (const auto& request : requests) {
        if (!request.validationError().isEmpty() || request.floating || request.width <= 0 || request.height <= 0) {
            continue;
        }
        const ViewId named = resolveViewByWindowId(request.windowId);
        const ViewId shown = m_compositor->shownTabFor(named);
        const ViewHot* const vh = m_compositor->views().hot(shown);
        if (!vh || vh->floating) {
            continue;
        }
        // A tag can show a window of another workspace. It gets its frame when it does not show any more.
        if (m_compositor->isViewVisibleOnActiveWorkspace(shown)) {
            m_skippedHiddenTiles.insert(shown.raw);
            continue;
        }
        if (vh->interactiveMoving || vh->interactiveResizing) {
            continue;
        }
        // A state that the strip does not know yet comes to it when the workspace shows.
        (void)takeMaximizeOfStrip(shown, request.screenId, request.maximizedToEdges);
        LayoutTransactionTarget target =
            layoutTarget(named, RectI{request.x, request.y, request.width, request.height}, request.screenId,
                         /*resizing=*/false);
        target.isInStrip = cachedLayoutMode(vh->workspace, request.screenId) == WorkspaceLayoutMode::Scroll;
        targets.push_back(target);
    }
    if (!targets.empty()) {
        recordEngineMoveTargets(targets);
        (void)m_compositor->beginLayoutTransaction(targets);
    }
}

void PlacementController::reportFloat(ViewId id)
{
    auto* const windows = m_compositor && m_runtime ? m_runtime->windowTracker() : nullptr;
    const ViewHot* const vh = windows ? m_compositor->views().hot(id) : nullptr;
    if (!vh || !vh->floating || vh->floatsWithoutChoice) {
        return; // The engine would take the float for one of the user, and keep the window out of the next layout.
    }
    const QString windowId = engineWindowIdForView(id);
    if (!m_floatsOfBefore.contains(id.raw)
        && (enginePlaceFor(id).isHeld || (windows->service() && windows->service()->isSuspensionFloat(windowId)))) {
        const ViewId floatHolder = tileHolderFor(id);
        const ViewId guardHolder =
            m_pendingOutputMoves.contains(floatHolder.raw) ? floatHolder : m_floatTogglePendingMoveHolder;
        const QScopedValueRollback<ViewId> floatGuard(m_floatTogglePendingMoveHolder, guardHolder);
        windows->setWindowFloating(windowId, true);
    }
}

void PlacementController::takeFloatLeftByMinimize(ViewId id)
{
    auto* const windows = m_compositor && m_runtime ? m_runtime->windowTracker() : nullptr;
    const ViewHot* const vh = windows ? m_compositor->views().hot(id) : nullptr;
    const ViewHot* const shown = vh ? m_compositor->views().hot(m_compositor->shownTabFor(id)) : nullptr;
    if (shown && !shown->minimized && !vh->floating && windows->isWindowFloating(engineWindowIdForView(id))) {
        const auto* const snapping = windows->snapEngine();
        if (!enginePlaceFor(id).isTiling() && !(snapping && snapping->isUserFloat(engineWindowIdForView(id)))) {
            // Its tile ended while it was minimized. A float of the user shows on the view at once.
            markFloatWithoutChoice(id);
        }
        applyEngineFloatingState(id, /*isFloating=*/true);
    }
}

void PlacementController::syncTiledStates()
{
    if (m_compositor) {
        m_compositor->syncAllViewTiledStates();
    }
    // A window that leaves the strip keeps its state, and a strip that takes it hears of the state then. The strip can
    // also keep the state for the window, so the record still tells which tab had it.
    for (auto it = m_maximizedByStrip.begin(); it != m_maximizedByStrip.end(); ++it) {
        if (!m_tilingHandler || !m_tilingHandler->isWindowTiled(canonicalIdForView(ViewId{it.key()}))) {
            it->screenId.clear();
        }
    }
}

bool PlacementController::takeMaximizeOfStrip(ViewId id, const QString& screenId, bool maximized)
{
    if (!m_tilingHandler || !m_tilingHandler->isScrollingScreen(screenId)) {
        return true;
    }
    const std::uint64_t holder = tileHolderFor(id).raw;
    const StripMaximize given{id, screenId};
    const auto known = m_maximizedByStrip.constFind(holder);
    const bool isKnown = known != m_maximizedByStrip.cend();
    const bool isMaximized = m_compositor->isViewMaximized(id);
    // The strip has not heard of this state: the window came maximized, it left the state while no strip had it, or
    // another tab of its group shows now.
    const bool isNews = maximized ? isKnown && known->view != id : !isKnown || *known != given;
    if (isMaximized != maximized && isNews) {
        return false;
    }
    if (maximized) {
        m_maximizedByStrip.insert(holder, given);
    } else {
        m_maximizedByStrip.remove(holder);
    }
    if (isMaximized != maximized) {
        const QScopedValueRollback<bool> guard(m_applyingStripMaximize, true);
        (void)m_compositor->setViewMaximized(id, maximized);
    }
    return true;
}

bool PlacementController::giveMaximizeToStrip(ViewId id)
{
    auto* const strip =
        m_runtime ? qobject_cast<PhosphorEngine::ScrollEngineBase*>(m_runtime->scrollEngine()) : nullptr;
    const QString windowId = engineWindowIdForView(id);
    // A column that scrolled away can lie over another output, so the strip tells where it is.
    const QString screenId = strip ? strip->screenForTrackedWindow(windowId) : QString();
    if (!strip || !m_compositor || m_compositor->shownTabFor(id) != id || !m_tilingHandler
        || !m_tilingHandler->isScrollingScreen(screenId) || !m_tilingHandler->isWindowTiled(windowId)) {
        return false;
    }
    const std::uint64_t holder = tileHolderFor(id).raw;
    const bool maximized = m_compositor->isViewMaximized(id);
    const bool isInStrip = strip->isInColumnMaximizedToEdges(windowId);
    // The answer comes with the next layout, and a fullscreen window gets none. So the record has the state before.
    if (maximized) {
        m_maximizedByStrip.insert(holder, StripMaximize{id, screenId});
    } else {
        m_maximizedByStrip.remove(holder);
    }
    if (isInStrip == maximized) {
        return true;
    }
    if (!strip->toggleMaximizeToEdges(screenId, windowId)) {
        if (isInStrip) {
            m_maximizedByStrip.insert(holder, StripMaximize{id, screenId});
        } else {
            m_maximizedByStrip.remove(holder);
        }
        const QScopedValueRollback<bool> guard(m_applyingStripMaximize, true);
        (void)m_compositor->setViewMaximized(id, isInStrip);
    }
    return true;
}

void PlacementController::floatOnScreen(ViewId id, const QString& screenId)
{
    auto* const windows = m_runtime ? m_runtime->windowTracker() : nullptr;
    const QString windowId = canonicalIdForView(tileHolderFor(id));
    if (!windows || !m_tilingHandler || windowId.isEmpty() || screenId.isEmpty()) {
        return;
    }
    // The old screen must let go of the window first. Then the engine of the next one takes it as a floating one.
    for (const PhosphorEngine::IPlacementEngine* const engine : std::array<const PhosphorEngine::IPlacementEngine*, 2>{
             m_runtime->autotileEngine(), m_runtime->scrollEngine()}) {
        const QString held = engine ? engine->screenForTrackedWindow(windowId) : QString();
        if (!held.isEmpty() && held != screenId) {
            m_tilingHandler->releaseWindowTracking(windowId, held);
        }
    }
    // The window has its place there already. The engine can remember an older one.
    const QScopedValueRollback<ViewId> placed(m_placedFloat, m_compositor->shownTabFor(id));
    windows->setWindowFloatingForScreen(windowId, screenId, /*floating=*/true);
    syncTiledStates();
}

void PlacementController::keepFloatAfterDrop(ViewId id)
{
    auto* const windows = m_compositor && m_runtime ? m_runtime->windowTracker() : nullptr;
    if (!windows || !m_compositor->views().alive(id) || enginePlaceFor(id).isHeld) {
        return; // The drop gave it a tile or a zone, or the window closed.
    }
    const QString windowId = canonicalIdForView(tileHolderFor(id));
    const QString screenId = engineScreenForView(id);
    const auto holdsElsewhere = [&](const PhosphorEngine::IPlacementEngine* engine) {
        const QString held = engine ? engine->screenForTrackedWindow(windowId) : QString();
        return !held.isEmpty() && held != screenId;
    };
    if (!windows->isWindowFloating(windowId) || holdsElsewhere(m_runtime->autotileEngine())
        || holdsElsewhere(m_runtime->scrollEngine())) {
        floatOnScreen(id, screenId);
    }
    if (const ViewHot* const vh = m_compositor->views().hot(id); vh && !vh->floating) {
        applyEngineFloatingState(id, /*isFloating=*/true);
    }
    // The engine can end the float and start it again during the drop. It is still the float of the user.
    (void)m_compositor->setViewFloating(id, true);
}

bool PlacementController::isOutputOff(const QString& screenId) const
{
    const auto& outputs = m_compositor->outputs();
    return std::ranges::any_of(outputs.ids(), [&](OutputId id) {
        const OutputHot* const hot = outputs.hot(id);
        return hot && !hot->enabled && screenIdForOutput(id) == screenId;
    });
}

QString PlacementController::waitingScreenOf(const QString& windowId) const
{
    if (!m_compositor) {
        return {};
    }
    // A hidden tab does not follow its group.
    const ViewHot* const vh = m_compositor->views().hot(m_compositor->shownTabFor(resolveViewByWindowId(windowId)));
    const OutputHot* const output = vh ? m_compositor->outputs().hot(vh->output) : nullptr;
    if (!output || output->enabled) {
        return {};
    }
    const auto known = m_screensThatAreOff.find(vh->output.raw);
    return known != m_screensThatAreOff.end() ? known->second : screenIdForOutput(vh->output);
}

QString PlacementController::windowScreenOf(const QString& windowId) const
{
    if (!m_compositor) {
        return {};
    }
    // The engine names a tab group by its first tab. The screen is that of the tab that shows.
    const ViewId shown = m_compositor->shownTabFor(resolveViewByWindowId(windowId));
    const ViewHot* const vh = m_compositor->views().hot(shown);
    if (!vh || !vh->mapped) {
        return {};
    }
    const OutputHot* const output = m_compositor->outputs().hot(vh->output);
    if (!output || !output->enabled) {
        return {};
    }
    return screenIdForOutput(vh->output);
}

void PlacementController::handleWindowScreenCrossing(ViewId id, const QString& prevScreen, const QString& currentScreen)
{
    if (!m_compositor || !id.isValid() || prevScreen.isEmpty() || currentScreen.isEmpty()
        || prevScreen == currentScreen) {
        return;
    }
    const ViewHot* const vh = m_compositor->views().hot(id);
    const ViewCold* const vc = m_compositor->views().cold(id);
    // A hidden first tab stays behind until it shows, so the tab that crosses moves the tile of the group.
    const ViewId holder = tileHolderFor(id);
    const EnginePlace place = enginePlaceFor(id);
    const QString nextScreen = engineScreenFor(id, currentScreen);
    const QString tileScreen = place.isHeld && place.isTiling() ? place.screenId : engineScreenFor(id, prevScreen);
    // A hidden tab that moves alone leaves the group in its place. A report that waited can name a tab that is hidden
    // now, and the group moved with it.
    const ViewId shown = m_compositor->shownTabFor(id);
    const bool movesGroup = shown == id || screenIdForView(shown) == currentScreen;
    const bool movesTile = movesGroup && tileScreen != currentScreen
        && !PhosphorIdentity::VirtualScreenId::samePhysical(tileScreen, currentScreen)
        && !leftGroupWithTileOn(id, currentScreen);
    auto* const windows = m_runtime ? m_runtime->windowTracker() : nullptr;
    if (vh && movesTile && vh->floating && vh->floatsWithoutChoice && windows && isManagedScreen(nextScreen)) {
        // The user did not ask for this float, so the window gets a place on a screen that tiles.
        (void)windows->relayWindowFloatingChanged(canonicalIdForView(holder), /*floating=*/false, nextScreen);
        applyEngineFloatingState(id, /*isFloating=*/false);
    }
    const bool movesFloat =
        vh && movesTile && vh->floating && windows && !m_compositor->isEffectiveDialog(vh->toplevel);
    // The engines end the float with their memory of the old screen, and a screen with the choice of no layout takes no
    // float. The float itself goes on.
    const QScopedValueRollback<ViewId> crossing(m_crossingFloat, movesFloat ? shown : m_crossingFloat);
    if (movesFloat) {
        floatOnScreen(id, nextScreen);
    }
    if (vh && vc && !vh->floating && m_tilingHandler && movesTile) {
        const bool isEffectiveDialog = m_compositor->isEffectiveDialog(vh->toplevel);
        if (!isEffectiveDialog) {
            const QString canonicalId = canonicalIdForView(holder);
            const QSize minSz = minSizeForEngines(id);
            (void)m_tilingHandler->handleWindowScreenCrossing(canonicalId, tileScreen, nextScreen, minSz,
                                                              /*eligibleForTiling=*/true);
            syncTiledStates();
        }
    }
    if (m_screenChangeHandler) {
        if (isOutputOff(prevScreen)) {
            // The user took the window off an output that is off, so it does not go back when the output is on.
            const auto endReturn = [&](ViewId tab) {
                m_screenChangeHandler->noteParkDropped(canonicalIdForView(tab), prevScreen);
            };
            endReturn(id);
            if (const TabGroupCold* const group = vh ? m_compositor->tabGroups().cold(vh->tabGroup) : nullptr;
                group && movesGroup) {
                std::for_each(group->views.begin(), group->views.end(), endReturn);
            }
        }
        if (movesGroup) {
            // The first tab has the zone of the group, and the group leaves it.
            m_screenChangeHandler->reportCrossing(PhosphorHost::toWindowId(holder), prevScreen, nextScreen);
        }
        if (holder != id) {
            m_screenChangeHandler->reportCrossing(PhosphorHost::toWindowId(id), prevScreen, nextScreen);
        }
    }
    queueZoneFrames();
}

void PlacementController::syncLiveViewScreens()
{
    if (!m_compositor) {
        return;
    }
    for (const std::uint64_t raw : std::as_const(m_liveViews)) {
        const QString sid = screenIdForView(ViewId{raw});
        if (!sid.isEmpty()) {
            m_viewLastScreen.insert(raw, sid);
        }
    }
    syncWaitingRules();
}

void PlacementController::syncWaitingRules()
{
    for (auto it = m_waitingRules.begin(); it != m_waitingRules.end(); ++it) {
        // The user moved none of these windows. The outputs did.
        if (const RulePlace now = rulePlaceFor(ViewId{it.key()}); !now.screen.isEmpty()) {
            *it = now;
            m_viewLastScreen.insert(it.key(), screenIdForView(ViewId{it.key()}));
        }
    }
}

void PlacementController::handleWindowsOnNewOutput()
{
    if (!m_compositor) {
        return;
    }
    // A window can go to an output that is as large as its old one without a new frame. Its next frame is then no move
    // to another output, which would give a window that still waits for its rule a place.
    syncWaitingRules();
    reevaluateAllWindowRules();
    // The engine heard of the output before the window was on it. A window that comes back is not told here, because
    // the engine keeps its place until the end of the change of the outputs.
    QSet<QString> firstScreens;
    QSet<std::uint64_t> firstViews;
    for (auto it = m_viewsWithoutScreen.begin(); it != m_viewsWithoutScreen.end();) {
        const QString screen = engineScreenForView(ViewId{*it});
        if (screen.isEmpty()) {
            ++it;
            continue;
        }
        firstScreens.insert(screen);
        firstViews.insert(*it);
        it = m_viewsWithoutScreen.erase(it);
    }
    if (!firstViews.isEmpty()) {
        announceOpenWindows(firstScreens, firstViews);
    }
}

void PlacementController::publishViewMetadata(ViewId id)
{
    if (!m_compositor || !m_runtime) {
        return;
    }
    const ViewHot* const vh = m_compositor->views().hot(id);
    const ViewCold* const vc = m_compositor->views().cold(id);
    if (!vh || !vc) {
        return;
    }
    if (auto* wt = m_runtime->windowTracker()) {
        const QString stableId = utf8ToQString(vc->stableId);
        const QString appId = utf8ToQString(vc->appId);
        const QString title = utf8ToQString(vc->title);
        // The engine knows a tab group by its first tab, so the state and the workspaces are those of the tab that
        // shows.
        const ViewId shown = m_compositor->shownTabFor(id);
        const ViewHot* const shownHot = m_compositor->views().hot(shown);
        const std::uint32_t wsPos = m_compositor->workspacePosition(shownHot ? shownHot->workspace : vh->workspace);
        const int desktopNumber = wsPos > 0 ? static_cast<int>(wsPos) : 1;
        const XdgToplevelHot* const tl = m_compositor->xdgToplevels().hot(vh->toplevel);
        const bool isTransient = tl != nullptr
            && (m_compositor->xdgToplevels().alive(tl->parent)
                || m_compositor->xdgToplevels().alive(tl->foreignParent));
        QVariantMap extended;
        extended.insert(QString(PhosphorProtocol::Service::WindowMetadataKey::IsMinimized),
                        shownHot && shownHot->minimized);
        extended.insert(QString(PhosphorProtocol::Service::WindowMetadataKey::IsDemandingAttention), vh->urgent);
        extended.insert(QString(PhosphorProtocol::Service::WindowMetadataKey::IsSticky), shownHot && shownHot->sticky);
        extended.insert(QString(PhosphorProtocol::Service::WindowMetadataKey::KeepAbove), vh->keepAbove);
        extended.insert(QString(PhosphorProtocol::Service::WindowMetadataKey::KeepBelow), vh->keepBelow);
        extended.insert(QString(PhosphorProtocol::Service::WindowMetadataKey::IsFocused),
                        m_compositor->activeView() == id);
        extended.insert(QString(PhosphorProtocol::Service::WindowMetadataKey::IsFullscreen),
                        m_compositor->isViewFullscreen(shown));
        extended.insert(QString(PhosphorProtocol::Service::WindowMetadataKey::IsMaximized),
                        m_compositor->isViewMaximized(shown));
        extended.insert(QString(PhosphorProtocol::Service::WindowMetadataKey::IsModal), tl ? tl->isModal : false);
        extended.insert(QString(PhosphorProtocol::Service::WindowMetadataKey::IsTransient), isTransient);
        // A hidden tab keeps an old frame. The frame of its group is that of the tab that shows.
        const RectI frame = m_compositor->viewFrameGeometry(shown);
        extended.insert(QString(PhosphorProtocol::Service::WindowMetadataKey::Width), frame.width);
        extended.insert(QString(PhosphorProtocol::Service::WindowMetadataKey::Height), frame.height);
        extended.insert(QString(PhosphorProtocol::Service::WindowMetadataKey::PositionX), frame.x);
        extended.insert(QString(PhosphorProtocol::Service::WindowMetadataKey::PositionY), frame.y);
        if (m_compositor->xdgToplevelTag().isActive()) {
            extended.insert(QString(PhosphorProtocol::Service::WindowMetadataKey::WindowTag),
                            utf8ToQString(vc->windowTag));
        }
        // The engine has one window for a tab group. The other tabs are not windows of the workspace.
        if (m_tileHolders.contains(id.raw)) {
            extended.insert(QString(PhosphorProtocol::Service::WindowMetadataKey::SkipTaskbar), true);
            extended.insert(QString(PhosphorProtocol::Service::WindowMetadataKey::SkipSwitcher), true);
        }
        const std::vector<WorkspaceId> viewWs = m_compositor->viewWorkspaces(shown);
        if (shownHot && !shownHot->sticky && wsPos > 0 && viewWs.size() >= 2) {
            QVariantList desktopPositions;
            desktopPositions.reserve(static_cast<qsizetype>(viewWs.size()));
            desktopPositions.append(desktopNumber);
            for (const WorkspaceId wid : viewWs) {
                const std::uint32_t pos = m_compositor->workspacePosition(wid);
                const int num = pos > 0 ? static_cast<int>(pos) : 0;
                if (num > 0 && !desktopPositions.contains(num)) {
                    desktopPositions.append(num);
                }
            }
            if (desktopPositions.size() >= 2) {
                extended.insert(QString(PhosphorProtocol::Service::WindowMetadataKey::VirtualDesktops),
                                desktopPositions);
            }
        }
        const auto windowType = m_compositor->isEffectiveDialog(vh->toplevel) ? PhosphorProtocol::WindowType::Dialog
                                                                              : PhosphorProtocol::WindowType::Normal;
        wt->setWindowMetadata(stableId, appId, appId, title, QString(), 0, desktopNumber, QString(),
                              static_cast<int>(windowType), extended);
        m_reportedFrames[id.raw].fillsOutput =
            m_compositor->isViewMaximized(shown) || m_compositor->isViewFullscreen(shown);
        // The state can give the window another place at once, and that place is reported before this one.
        const ViewHot* const placed = m_compositor->views().hot(shown);
        reportFrame(id, stableId, placed ? placed->geometry : RectI{}, m_compositor->viewFrameGeometry(shown));
    }
}

LayoutTransactionTarget PlacementController::layoutTarget(ViewId id, RectI frame, const QString& screenId,
                                                          bool resizing)
{
    const RectI placeFrame = resizing ? RectI{} : frame;
    takeFrameOfPlace(id, frame);
    if (m_compositor->isViewMaximized(m_compositor->shownTabFor(id)) && m_tilingHandler
        && !m_tilingHandler->isScrollingScreen(engineScreenFor(id, screenId))) {
        const OutputHot* const output = m_compositor->outputs().hot(outputIdForScreenId(screenId));
        if (output && !output->workArea().isEmpty()) {
            frame = output->workArea();
        }
    }
    return LayoutTransactionTarget{
        .view = id,
        .targetGeometry = m_compositor->frameToContentGeometry(id, frame),
        .resizing = resizing,
        .placeFrame = placeFrame,
        .output = outputIdForScreenId(screenId),
        .part = stripOf({}, screenId).part,
    };
}

LayoutTransactionTarget PlacementController::tileTarget(ViewId id, const RectI& frame, const QString& screenId)
{
    LayoutTransactionTarget target = layoutTarget(id, frame, screenId, /*resizing=*/false);
    target.isInStrip = m_tilingHandler && m_tilingHandler->isScrollingScreen(screenId);
    return target;
}

LayoutTransactionTarget PlacementController::resizeTarget(ViewId id, const RectI& frame, OutputId output, bool resizing)
{
    LayoutTransactionTarget target = layoutTarget(id, frame, screenIdAtRect(frame), resizing);
    if (output.isValid()) {
        target.output = output;
    }
    const QString screenId = engineScreenForView(id);
    target.part = stripOf({}, screenId).part;
    target.isInStrip = m_tilingHandler && m_tilingHandler->isScrollingScreen(screenId);
    return target;
}

void PlacementController::takeSkippedTiles(std::vector<LayoutTransactionTarget>& targets)
{
    if (m_skippedTiles.isEmpty()) {
        return;
    }
    // A view that has no tile now left the layout during the resize.
    std::erase_if(targets, [this](const LayoutTransactionTarget& target) {
        return !m_compositor->hasTiledPlace(target.view);
    });
    const QHash<std::uint64_t, SkippedTile> tiles = std::exchange(m_skippedTiles, {});
    for (auto it = tiles.cbegin(); it != tiles.cend(); ++it) {
        if (m_tileHolders.contains(it.key())) {
            // The window joined a tab group during the resize. The group has the tile of its first tab.
            continue;
        }
        const ViewId shown = m_compositor->shownTabFor(ViewId{it.key()});
        const ViewHot* const vh = m_compositor->views().hot(shown);
        if (!vh || !m_compositor->hasTiledPlace(shown)) {
            continue;
        }
        if (!vh->mapped) {
            // The tab that showed closes. The tile is for the next tab of its group.
            m_skippedTiles.insert(it.key(), it.value());
            continue;
        }
        // The held tile is newer than another target of the view, and the last target applies.
        targets.push_back(tileTarget(shown, it->frame, it->screenId));
    }
}

std::uint64_t PlacementController::applyAtomicLayout(const QVector<PhosphorEngine::WindowFrameProposal>& frames,
                                                     bool resizing, OutputId output)
{
    if (!m_compositor || (frames.isEmpty() && (resizing || m_skippedTiles.isEmpty()))) {
        return 0;
    }
    std::vector<LayoutTransactionTarget> targets;
    targets.reserve(static_cast<std::size_t>(frames.size()));
    for (const auto& entry : frames) {
        if (!entry.geometry.isValid() || entry.geometry.width() <= 0 || entry.geometry.height() <= 0) {
            continue;
        }
        const ViewId vid = resolveViewByWindowId(entry.windowId);
        if (!vid.isValid()) {
            continue;
        }
        const RectI frame{entry.geometry.x(), entry.geometry.y(), entry.geometry.width(), entry.geometry.height()};
        targets.push_back(resizeTarget(vid, frame, output, resizing));
    }
    if (!resizing) {
        takeSkippedTiles(targets);
    }
    if (targets.empty()) {
        return 0;
    }
    const std::uint64_t timeoutNs =
        resizing ? LayoutTransactionManager::kInteractiveResizeTimeoutNs : LayoutTransactionManager::kDefaultTimeoutNs;
    recordEngineMoveTargets(targets);
    return m_compositor->beginLayoutTransaction(targets, timeoutNs);
}

// ── IPlacementDragObserver ───────────────────────────────────────────────────

int PlacementController::activeQtModifiers() const noexcept
{
    if (!m_compositor) {
        return 0;
    }
    const std::uint32_t mask = m_compositor->input().keymap().activeModifiers();
    int mods = 0;
    if ((mask & ModShift) != 0) {
        mods |= static_cast<int>(Qt::ShiftModifier);
    }
    if ((mask & ModCtrl) != 0) {
        mods |= static_cast<int>(Qt::ControlModifier);
    }
    if ((mask & ModAlt) != 0) {
        mods |= static_cast<int>(Qt::AltModifier);
    }
    if ((mask & ModSuper) != 0) {
        mods |= static_cast<int>(Qt::MetaModifier);
    }
    return mods;
}

int PlacementController::activeQtMouseButtons() const noexcept
{
    if (!m_compositor) {
        return 0;
    }
    const auto& pressed = m_compositor->input().pressedButtons();
    if (pressed.empty()) {
        return 0;
    }
    int buttons = 0;
    for (const std::uint32_t code : pressed) {
        if (code == BTN_LEFT) {
            buttons |= static_cast<int>(Qt::LeftButton);
        } else if (code == BTN_RIGHT) {
            buttons |= static_cast<int>(Qt::RightButton);
        } else if (code == BTN_MIDDLE) {
            buttons |= static_cast<int>(Qt::MiddleButton);
        } else if (code == BTN_SIDE) {
            buttons |= static_cast<int>(Qt::BackButton);
        } else if (code == BTN_EXTRA) {
            buttons |= static_cast<int>(Qt::ForwardButton);
        }
    }
    return buttons;
}

QString PlacementController::dragIdFor(ViewId id, const QString& stableId) const
{
    const QString dragId = id.isValid() ? engineWindowIdForView(id) : QString();
    return dragId.isEmpty() ? stableId : dragId;
}

void PlacementController::beginEngineDrag(ViewId id, const QString& dragId)
{
    m_dragId = dragId;
    m_transport->callFireAndForget(this, QString(PhosphorProtocol::Service::Interface::WindowDrag),
                                   QStringLiteral("beginDrag"),
                                   QVariantList{
                                       dragId,
                                       static_cast<int>(std::lround(m_dragFrame.x())),
                                       static_cast<int>(std::lround(m_dragFrame.y())),
                                       static_cast<int>(std::lround(m_dragFrame.width())),
                                       static_cast<int>(std::lround(m_dragFrame.height())),
                                       id.isValid() ? engineScreenForView(id) : QString(),
                                       activeQtMouseButtons(),
                                   },
                                   QStringLiteral("WindowDrag.beginDrag"));
}

QString PlacementController::cancelEngineDragOfOldName(const QString& dragId)
{
    // The window joined another group, or the first tab of its own one left. The engine ends a drag only with the name
    // that began it, and a drop would place the window that has this name now.
    const QString begun = std::exchange(m_dragId, dragId);
    if (begun.isEmpty() || begun == dragId) {
        return {};
    }
    const int cursorX = m_compositor ? static_cast<int>(std::lround(m_compositor->input().pointerX())) : 0;
    const int cursorY = m_compositor ? static_cast<int>(std::lround(m_compositor->input().pointerY())) : 0;
    m_transport->callFireAndForget(
        this, QString(PhosphorProtocol::Service::Interface::WindowDrag), QStringLiteral("endDrag"),
        QVariantList{begun, cursorX, cursorY, 0, 0, /*cancelled=*/true}, QStringLiteral("WindowDrag.endDrag"));
    return begun;
}

void PlacementController::renameEngineDrag()
{
    if (!m_transport || m_transport->isDetached() || !m_dragTracker || !m_dragTracker->isDragging()) {
        return;
    }
    const QString stableId = m_dragTracker->draggedStableId();
    const ViewId id = resolveViewByWindowId(stableId);
    const ViewHot* const vh = m_compositor->views().hot(id);
    if (!vh || !vh->interactiveMoving) {
        return; // The move ends, see onDragStopped().
    }
    const QString dragId = dragIdFor(id, stableId);
    const QString begun = cancelEngineDragOfOldName(dragId);
    if (begun.isEmpty()) {
        return;
    }
    if (m_compositor->shownTabFor(id) != id) {
        return; // The window is a hidden tab of another group now, and the user does not hold that group.
    }
    beginEngineDrag(id, dragId);
    layOutTabThatLeft(begun);
    // The user can drop the window without another motion, and the engine needs the pointer to find the zone.
    onDragMoved(stableId, QPointF(m_compositor->input().pointerX(), m_compositor->input().pointerY()));
}

void PlacementController::layOutTabThatLeft(const QString& dragId)
{
    // The engine left the tab out of its layouts while it held it for dragged. A window that joined another group has
    // the name of that group now, and the place of it.
    const ViewId left = resolveViewByWindowId(dragId);
    if (left.isValid() && isViewManagedByPlacement(left) && engineWindowIdForView(left) == dragId) {
        layOutAgain(left);
    }
}

void PlacementController::onDragStarted(PhosphorCompositor::WindowId window, const QString& stableId,
                                        const QRectF& frameGeometry)
{
    if (!m_transport || m_transport->isDetached()) {
        return;
    }
    const ViewId vid = window.isValid() ? PhosphorHost::toViewId(window) : resolveViewByWindowId(stableId);
    if (m_snapHandler && window.isValid()) {
        m_snapHandler->storePreSnapGeometry(window, frameGeometry);
    }
    m_dragFrame = frameGeometry;
    beginEngineDrag(vid, dragIdFor(vid, stableId));
}

void PlacementController::onDragMoved(const QString& stableId, const QPointF& cursorPos)
{
    if (!m_transport || m_transport->isDetached()) {
        return;
    }
    const ViewId vid = resolveViewByWindowId(stableId);
    const QString dragId = dragIdFor(vid, stableId);
    const int modifiers = activeQtModifiers();
    const int mouseButtons = activeQtMouseButtons();
    m_transport->sendOneWay(QString(PhosphorProtocol::Service::Interface::WindowDrag),
                            QStringLiteral("updateDragCursor"),
                            QVariantList{
                                dragId,
                                static_cast<int>(std::lround(cursorPos.x())),
                                static_cast<int>(std::lround(cursorPos.y())),
                                modifiers,
                                mouseButtons,
                            });
}

void PlacementController::onDragStopped(PhosphorCompositor::WindowId window, const QString& stableId, bool cancelled)
{
    if (!m_transport || m_transport->isDetached()) {
        return;
    }
    const ViewId vid = window.isValid() ? PhosphorHost::toViewId(window) : resolveViewByWindowId(stableId);
    const QString dropPreMoveScreen = vid.isValid() ? m_pendingDropCrossings.take(tileHolderFor(vid).raw) : QString{};
    const QString dragId = dragIdFor(vid, stableId);
    const int cursorX = m_compositor ? static_cast<int>(std::lround(m_compositor->input().pointerX())) : 0;
    const int cursorY = m_compositor ? static_cast<int>(std::lround(m_compositor->input().pointerY())) : 0;
    const int modifiers = activeQtModifiers();
    const int mouseButtons = activeQtMouseButtons();
    // The tracker compares the frames, so a drag that ends where it began is a cancelled move for it. The compositor
    // knows whether the user moved the window. A window that keeps its maximized or fullscreen area did not move.
    const bool inState = m_compositor && (m_compositor->isViewMaximized(vid) || m_compositor->isViewFullscreen(vid));
    const bool effectiveCancelled =
        window.isValid() && m_moveEndCancelled ? *m_moveEndCancelled || (cancelled && inState) : cancelled;
    // A window that the user drops on a title bar has the name of that group now.
    (void)cancelEngineDragOfOldName(dragId);
    m_dragId.clear();

    const ViewHot* const dragged = m_compositor ? m_compositor->views().hot(vid) : nullptr;
    const bool isFloatOfUser = dragged && dragged->floating && !dragged->floatsWithoutChoice && !effectiveCancelled
        && !m_compositor->isEffectiveDialog(dragged->toplevel);
    // The engine floats the window during this call, and the window stays at the pointer.
    const QScopedValueRollback<ViewId> placed(m_placedFloat, m_compositor ? m_compositor->shownTabFor(vid) : vid);
    const QScopedValueRollback<bool> drop(m_isDropEnding, true);
    m_transport->callAsync(
        this, QString(PhosphorProtocol::Service::Interface::WindowDrag), QStringLiteral("endDrag"),
        QVariantList{dragId, cursorX, cursorY, modifiers, mouseButtons, effectiveCancelled},
        [this, fallbackVid = vid, fallbackDragId = dragId, effectiveCancelled, isFloatOfUser, dropPreMoveScreen,
         start = m_moveStart](const PhosphorCompositor::TransportReply& reply) {
            if (!reply.ok || !m_compositor || reply.count() < 1) {
                return;
            }
            if (effectiveCancelled) {
                takePlaceAfterCancel(fallbackVid, start);
            }
            const QVariant raw = reply.unwrappedAt(0);
            if (!raw.canConvert<PhosphorProtocol::DragOutcome>()) {
                return;
            }
            const auto outcome = raw.value<PhosphorProtocol::DragOutcome>();
            if (!outcome.validationError().isEmpty()) {
                return;
            }
            ViewId targetVid = resolveViewByWindowId(outcome.windowId);
            if (!targetVid.isValid()) {
                targetVid = fallbackVid;
            }
            if (!targetVid.isValid() || !m_compositor->views().alive(targetVid)) {
                return;
            }
            targetVid = m_compositor->shownTabFor(targetVid);
            const QString outcomeWindowId = outcome.windowId.isEmpty() ? fallbackDragId : outcome.windowId;
            const QScopedValueRollback<ViewId> placed(m_placedFloat, targetVid);
            const QScopedValueRollback<bool> drop(m_isDropEnding, true);
            switch (outcome.action) {
            case PhosphorProtocol::DragOutcome::ApplySnap:
                if (outcome.width > 0 && outcome.height > 0) {
                    if (m_transport && !m_transport->isDetached() && !outcome.zoneId.isEmpty()) {
                        const QString screenId =
                            outcome.targetScreenId.isEmpty() ? screenIdForView(targetVid) : outcome.targetScreenId;
                        m_transport->sendOneWay(QString(PhosphorProtocol::Service::Interface::Snap),
                                                QStringLiteral("windowSnapped"),
                                                QVariantList{outcomeWindowId, outcome.zoneId, screenId});
                    }
                    const RectI frame{outcome.x, outcome.y, outcome.width, outcome.height};
                    updateZoneFrame(targetVid, frame);
                    const LayoutTransactionTarget target{
                        targetVid, m_compositor->frameToContentGeometry(targetVid, frame),
                        /*resizing=*/false, /*placeFrame=*/frame, outputIdForScreenId(outcome.targetScreenId)};
                    recordEngineMoveTargets({target});
                    (void)m_compositor->beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1));
                }
                break;
            case PhosphorProtocol::DragOutcome::ApplyFloat: {
                const ViewHot* const dropped = m_compositor->views().hot(targetVid);
                const RectI own = dropped && !dropped->floating ? ownFrameOf(targetVid) : RectI{};
                if (m_runtime && m_runtime->windowTracker()) {
                    m_runtime->windowTracker()->setWindowFloating(outcomeWindowId, true);
                }
                applyEngineFloatingState(targetVid, true);
                // The window stays at the pointer and gets its own size.
                restoreFreeSize(targetVid, own.width, own.height);
                break;
            }
            case PhosphorProtocol::DragOutcome::RestoreSize:
                restoreFreeSize(targetVid, outcome.width, outcome.height);
                break;
            case PhosphorProtocol::DragOutcome::NotifyDragOutUnsnap:
                if (m_runtime && m_runtime->windowTracker()) {
                    m_runtime->windowTracker()->notifyDragOutUnsnap(outcomeWindowId);
                }
                break;
            case PhosphorProtocol::DragOutcome::CancelSnap:
            case PhosphorProtocol::DragOutcome::NoOp:
                break;
            }
            if (!effectiveCancelled && outcome.action != PhosphorProtocol::DragOutcome::ApplySnap) {
                settleDroppedView(targetVid);
                if (isFloatOfUser) {
                    keepFloatAfterDrop(targetVid);
                } else if (const ViewHot* const vh = m_compositor->views().hot(targetVid); vh && vh->floating
                           && isManagedScreen(engineScreenForView(targetVid))
                           && m_runtime->windowTracker()->isWindowFloating(engineWindowIdForView(targetVid))) {
                    // On a screen that tiles, a drop out of the layout is a float that the user makes.
                    (void)m_compositor->setViewFloating(targetVid, true);
                }
            }
            if (!dropPreMoveScreen.isEmpty() && outcome.action != PhosphorProtocol::DragOutcome::ApplySnap) {
                const QString currentScreen = screenIdForView(targetVid);
                if (!currentScreen.isEmpty()
                    && !PhosphorIdentity::VirtualScreenId::samePhysical(dropPreMoveScreen, currentScreen)) {
                    handleWindowScreenCrossing(targetVid, dropPreMoveScreen, currentScreen);
                    evaluateWindowRules(targetVid, /*isInitialOpen=*/false);
                }
            }
        });
}

// ── IPlacementScreenChangeObserver ───────────────────────────────────────────

void PlacementController::onReplayCrossing(PhosphorCompositor::WindowId window, const QString& oldScreenId,
                                           const QString& newScreenId)
{
    handleWindowScreenCrossing(PhosphorHost::toViewId(window), oldScreenId, newScreenId);
}

void PlacementController::onSettleVerdicts(const PhosphorProtocol::OutputSettleVerdictList& verdicts,
                                           const QHash<QString, QString>& /*sources*/)
{
    if (!m_compositor || !m_running) {
        return;
    }
    const QScopedValueRollback<bool> settleGuard(m_applyingSettleVerdicts, true);
    const QPointer<PlacementController> self(this);
    for (const auto& verdict : verdicts) {
        if (!self || !m_running || !m_compositor) {
            return;
        }
        if (!verdict.validationError().isEmpty()) {
            continue;
        }
        const ViewId vid = resolveViewByWindowId(verdict.windowId);
        if (!vid.isValid()) {
            continue;
        }
        if (verdict.verdict == PhosphorProtocol::OutputSettleVerdict::EvacueeFloat) {
            applyEngineFloatingState(vid, true);
            if (!self || !m_running || !m_compositor) {
                return;
            }
        }
    }
}

void PlacementController::onScreenChangeFinished()
{
    if (m_snapHandler && m_compositor) {
        // Re-check any desktop-arrival parks whose views are now visible.
        const auto& ids = m_compositor->views().ids();
        for (const ViewId vid : ids) {
            if (!m_compositor->isViewVisibleOnActiveWorkspace(vid)) {
                continue;
            }
            const ViewCold* const vc = m_compositor->views().cold(vid);
            if (!vc) {
                continue;
            }
            const QString canonicalId = canonicalIdForView(*vc);
            if (m_snapHandler->desktopArrivalParks().contains(canonicalId)) {
                m_snapHandler->desktopArrivalParks().cancel(canonicalId);
            }
        }
    }
    if (!m_host.outputs().isEmpty()) {
        m_userCrossedFromDuringSettle.clear();
    }
    executePendingOutputMoves();
}

// ── Static PlacementObserver trampolines ─────────────────────────────────────

void PlacementController::cbOutputAdded(void* userData, OutputId id, const OutputHot& hot, const OutputCold& cold)
{
    static_cast<PlacementController*>(userData)->handleOutputAdded(id, hot, cold);
}

void PlacementController::cbOutputUpdated(void* userData, OutputId id, const OutputHot& hot, const OutputCold& cold)
{
    static_cast<PlacementController*>(userData)->handleOutputUpdated(id, hot, cold);
}

void PlacementController::cbOutputAboutToBeRemoved(void* userData, OutputId id)
{
    static_cast<PlacementController*>(userData)->handleOutputAboutToBeRemoved(id);
}

void PlacementController::cbOutputRemoved(void* userData, OutputId id)
{
    static_cast<PlacementController*>(userData)->handleOutputRemoved(id);
}

void PlacementController::cbOutputWorkAreaChanged(void* userData, OutputId id, const OutputHot& hot,
                                                  const OutputCold& cold)
{
    static_cast<PlacementController*>(userData)->handleOutputWorkAreaChanged(id, hot, cold);
}

RectI PlacementController::cbViewOpening(void* userData, ViewId id)
{
    return static_cast<PlacementController*>(userData)->handleViewOpening(id);
}

void PlacementController::cbViewMapped(void* userData, ViewId id)
{
    static_cast<PlacementController*>(userData)->handleViewMapped(id);
}

void PlacementController::cbViewUnmapped(void* userData, ViewId id)
{
    static_cast<PlacementController*>(userData)->handleViewUnmapped(id);
}

void PlacementController::cbViewDestroyed(void* userData, ViewId id)
{
    static_cast<PlacementController*>(userData)->handleViewDestroyed(id);
}

void PlacementController::cbViewGeometryChanged(void* userData, ViewId id, const RectI& geometry)
{
    static_cast<PlacementController*>(userData)->handleViewGeometryChanged(id, geometry);
}

void PlacementController::cbLayoutEndedByOrder(void* userData, ViewId id)
{
    static_cast<PlacementController*>(userData)->handleLayoutEndedByOrder(id);
}

void PlacementController::cbViewOutputOrderAboutToRun(void* userData, ViewId id, OutputId targetOutput,
                                                      WorkspaceId targetWorkspace, bool movesWholeGroup)
{
    static_cast<PlacementController*>(userData)->handleViewOutputOrderAboutToRun(id, targetOutput, targetWorkspace,
                                                                                 movesWholeGroup);
}

void PlacementController::cbViewOutputOrderFinished(void* userData, ViewId id, OutputId targetOutput,
                                                    WorkspaceId targetWorkspace, bool movesWholeGroup, bool succeeded)
{
    static_cast<PlacementController*>(userData)->handleViewOutputOrderFinished(id, targetOutput, targetWorkspace,
                                                                               movesWholeGroup, succeeded);
}

void PlacementController::cbViewGeometryChosen(void* userData, ViewId id)
{
    static_cast<PlacementController*>(userData)->handleViewGeometryChosen(id);
}

void PlacementController::cbViewJoinedTabGroup(void* userData, ViewId id)
{
    static_cast<PlacementController*>(userData)->handleViewJoinedTabGroup(id);
}

void PlacementController::cbViewFocusChanged(void* userData, ViewId id)
{
    static_cast<PlacementController*>(userData)->handleViewFocusChanged(id);
}

void PlacementController::cbOverviewZone(void* userData, ViewId view, OutputId output, WorkspaceId workspace,
                                         const OverviewZone& zone)
{
    static_cast<PlacementController*>(userData)->putInZone(view, output, workspace, zone);
}

void PlacementController::cbActiveOutputChanged(void* userData)
{
    Q_EMIT static_cast<PlacementController*>(userData)->activeOutputChanged();
}

void PlacementController::cbViewMetadataChanged(void* userData, ViewId id)
{
    static_cast<PlacementController*>(userData)->handleViewMetadataChanged(id);
}

void PlacementController::cbViewStateChanged(void* userData, ViewId id)
{
    static_cast<PlacementController*>(userData)->handleViewStateChanged(id);
}

void PlacementController::cbViewFloatChosen(void* userData, ViewId id, bool isFloating)
{
    static_cast<PlacementController*>(userData)->handleViewFloatChosen(id, isFloating);
}

void PlacementController::cbViewSizeHintsChanged(void* userData, ViewId id)
{
    static_cast<PlacementController*>(userData)->reportMinSizeIfChanged(id);
}

bool PlacementController::cbIsViewManagedByPlacement(void* userData, ViewId id)
{
    return static_cast<PlacementController*>(userData)->isViewManagedByPlacement(id);
}

RectI PlacementController::cbViewCrop(void* userData, ViewId id)
{
    return static_cast<PlacementController*>(userData)->cropFor(id);
}

void PlacementController::cbStripPlaces(void* userData, OutputId output, std::vector<OverviewStripPlace>& out)
{
    const auto* const self = static_cast<const PlacementController*>(userData);
    if (!self->m_running || !self->m_compositor) {
        return;
    }
    const WorkspaceId workspace = self->m_compositor->activeWorkspaceForOutput(output);
    const QStringList parts = self->partsOf(output);
    const QStringList leftOut = self->windowIdsWithoutPlaceInView();
    for (const QString& screenId : parts.isEmpty() ? QStringList{self->screenIdForOutput(output)} : parts) {
        if (self->cachedLayoutMode(workspace, screenId) != WorkspaceLayoutMode::Scroll) {
            continue;
        }
        const std::size_t first = out.size();
        self->collectStripPlaces(screenId, workspace, leftOut, out);
        const RectI area = self->partArea(screenId);
        for (OverviewStripPlace& place : std::span(out).subspan(first)) {
            place.area = area;
            place.part = stripOf(output, screenId).part;
        }
    }
}

bool PlacementController::cbViewMoveResizeStarted(void* userData, ViewId id, bool isResize, std::uint32_t edges,
                                                  const RectI& startGeometry)
{
    return static_cast<PlacementController*>(userData)->handleViewMoveResizeStarted(id, isResize, edges, startGeometry);
}

void PlacementController::cbViewMoveResizeUpdated(void* userData, ViewId id, bool isResize, std::uint32_t edges,
                                                  double pointerX, double pointerY, std::int32_t dxTotal,
                                                  std::int32_t dyTotal)
{
    static_cast<PlacementController*>(userData)->handleViewMoveResizeUpdated(id, isResize, edges, pointerX, pointerY,
                                                                             dxTotal, dyTotal);
}

void PlacementController::cbViewMoveResizeFinished(void* userData, ViewId id, bool isResize, bool cancelled)
{
    static_cast<PlacementController*>(userData)->handleViewMoveResizeFinished(id, isResize, cancelled);
}

void PlacementController::cbLayoutTransactionCompleted(void* userData, std::uint64_t txId, bool timedOut)
{
    static_cast<PlacementController*>(userData)->handleLayoutTransactionCompleted(txId, timedOut);
}

void PlacementController::cbFrameFinished(void* userData, std::uint64_t frameSequence)
{
    static_cast<PlacementController*>(userData)->handleFrameFinished(frameSequence);
}

void PlacementController::cbWorkspaceChanged(void* userData, WorkspaceId activeWorkspace)
{
    static_cast<PlacementController*>(userData)->handleWorkspaceChanged(activeWorkspace);
}

bool PlacementController::cbWorkspaceHasSettings(void* userData, WorkspaceId id)
{
    return static_cast<const PlacementController*>(userData)->hasWorkspaceSettings(id);
}

void PlacementController::cbWindowSwitchChanged(void* userData)
{
    if (SwitcherView* const view = static_cast<PlacementController*>(userData)->m_switcherView.get()) {
        view->sync();
    }
}

void PlacementController::cbSessionLockedChanged(void* userData, bool locked)
{
    if (auto* const self = static_cast<PlacementController*>(userData); self->m_ipcHost) {
        self->m_ipcHost->setSessionLocked(locked);
    }
}

void PlacementController::cbWorkspacesUpdated(void* userData)
{
    static_cast<PlacementController*>(userData)->handleWorkspacesUpdated();
}

static std::optional<PhosphorZones::AssignmentEntry::Mode> engineModeOf(WorkspaceLayoutMode mode)
{
    switch (mode) {
    case WorkspaceLayoutMode::Scroll:
        return PhosphorZones::AssignmentEntry::Scrolling;
    case WorkspaceLayoutMode::Snap:
        return PhosphorZones::AssignmentEntry::Snapping;
    case WorkspaceLayoutMode::Autotile:
    case WorkspaceLayoutMode::Luau:
        return PhosphorZones::AssignmentEntry::Autotile;
    case WorkspaceLayoutMode::Default:
    case WorkspaceLayoutMode::Off:
        break;
    }
    return std::nullopt;
}

/// The desktops of the switches for this session that apply to @p desktop, the one in effect first. Desktop 0 is all.
static QList<int> sessionSwitchesFor(const PhosphorZones::LayoutRegistry& layouts, const QString& screenId, int desktop)
{
    QList<int> desktops;
    for (const int candidate : {desktop, 0}) {
        if (layouts.hasSessionAssignment(screenId, candidate, QString{})) {
            desktops.append(candidate);
        }
    }
    return desktops;
}

bool PlacementController::cbWorkspaceLayoutModeChanged(void* userData, WorkspaceId workspace,
                                                       WorkspaceLayoutMode /*mode*/, std::string_view /*scriptId*/,
                                                       bool chosen)
{
    return static_cast<PlacementController*>(userData)->handleWorkspaceLayoutModeChanged(workspace, chosen);
}

bool PlacementController::cbIsWorkspaceLayoutModeSaved(void* userData, WorkspaceId workspace)
{
    auto* const self = static_cast<PlacementController*>(userData);
    auto* const layouts = self->m_running && self->m_runtime ? self->m_runtime->layoutManager() : nullptr;
    if (!layouts) {
        return true;
    }
    // The user can have repaired the file, and the checks below read its entries.
    layouts->rereadRulesAfterFailure();
    if (self->m_unsavedModeWorkspaces.contains(workspace.raw)) {
        return false;
    }
    using Mode = PhosphorZones::AssignmentEntry::Mode;
    const auto* const settings = self->m_runtime->settings();
    const int desktop = static_cast<int>(self->m_compositor->workspacePosition(workspace));
    const auto outputs = self->outputsOfWorkspace(workspace);
    if (self->m_compositor->workspaceLayoutMode(workspace) == WorkspaceLayoutMode::Off) {
        // "Off" of the workspace names the outputs and the parts. Something else can have turned one of them on since.
        return std::ranges::all_of(outputs, [&](OutputId output) {
            const QString screenId = self->screenIdForOutput(output);
            return screenId.isEmpty()
                || std::ranges::all_of(QStringList{screenId} + self->partsOf(output), [&](const QString& place) {
                       return std::ranges::all_of(std::array{Mode::Snapping, Mode::Autotile, Mode::Scrolling},
                                                  [&](Mode mode) {
                                                      return settings->isDesktopDisabled(mode, place, desktop);
                                                  });
                   });
        });
    }
    if (outputs.empty()) {
        // The choice of the user waits for an output, and a repeat changes nothing. A restored mode has less effect.
        const auto waiting = self->m_waitingModes.find(workspace.raw);
        return waiting != self->m_waitingModes.end() && waiting->second == ModeChange::ChosenBefore;
    }
    if (self->m_offWorkspaces.contains(workspace.raw)) {
        // The choice that ended "off" had no output, so the first one with an output ends it.
        return false;
    }
    if (desktop == 0) {
        return true;
    }
    const auto engineMode = engineModeOf(self->m_compositor->workspaceLayoutMode(workspace));
    // An output that was disabled at the choice did not get the mode, and something else can have changed it since.
    const QString algorithm = self->requestedAlgorithm(workspace);
    const auto lacksMode = [&](const QString& screenId) {
        if (screenId.isEmpty()) {
            return false;
        }
        // A switch that is only for this session hides the saved mode. A rule that is off has no effect.
        const QList<int> switches = sessionSwitchesFor(*layouts, screenId, desktop);
        const bool isSwitched = !switches.isEmpty();
        const bool isSaved = layouts->hasEnabledAssignment(screenId, desktop, QString{});
        if (!engineMode) {
            return isSwitched || isSaved;
        }
        if (!isSaved || !layouts->exactContextDeclaresEngineMode(screenId, desktop, QString{})) {
            return true;
        }
        const auto isOther = [&](const PhosphorZones::AssignmentEntry& entry) {
            return entry.effectiveModeId() != PhosphorZones::AssignmentEntry::wireStringForMode(*engineMode)
                || (!algorithm.isEmpty() && entry.tilingAlgorithm != algorithm);
        };
        return isOther(layouts->exactContextEntry(screenId, desktop, QString{}))
            || (isSwitched && isOther(layouts->sessionAssignments().value({screenId, switches.first(), QString{}})));
    };
    // The choice of the mode that the workspace has turns the placement on where the settings turned it off since.
    const auto isOffForMode = [&](const QString& place) {
        return engineMode && settings->isDesktopDisabled(*engineMode, place, desktop);
    };
    return std::ranges::none_of(outputs, [&](OutputId output) {
        const QString screenId = self->screenIdForOutput(output);
        return lacksMode(screenId) || isOffForMode(screenId)
            || std::ranges::any_of(self->partsOf(output), [&](const QString& part) {
                   return !self->m_partsKeptOff.contains(part)
                       && (isOffForMode(part) || self->isPartOff(workspace, part));
               });
    });
}

void PlacementController::cbTabGroupsChanged(void* userData)
{
    static_cast<PlacementController*>(userData)->handleTabGroupsChanged();
}

void PlacementController::cbPortalsChanged(void* userData)
{
    static_cast<PlacementController*>(userData)->handlePortalsChanged();
}

void PlacementController::cbScratchpadsChanged(void* userData)
{
    static_cast<PlacementController*>(userData)->handleScratchpadsChanged();
}

void PlacementController::cbActivationRequested(void* userData, ViewId id, std::string_view /*appId*/)
{
    static_cast<PlacementController*>(userData)->handleViewStateChanged(id);
}

bool PlacementController::cbPointerSwipeBegin(void* userData, std::uint32_t timeMs, std::uint32_t fingers)
{
    return static_cast<PlacementController*>(userData)->handlePointerSwipeBegin(timeMs, fingers);
}

bool PlacementController::cbPointerSwipeUpdate(void* userData, std::uint32_t timeMs, double dx, double dy)
{
    return static_cast<PlacementController*>(userData)->handlePointerSwipeUpdate(timeMs, dx, dy);
}

bool PlacementController::cbPointerSwipeEnd(void* userData, std::uint32_t timeMs, bool cancelled)
{
    return static_cast<PlacementController*>(userData)->handlePointerSwipeEnd(timeMs, cancelled);
}

bool PlacementController::cbPointerPinchBegin(void* userData, std::uint32_t timeMs, std::uint32_t fingers)
{
    return static_cast<PlacementController*>(userData)->handlePointerPinchBegin(timeMs, fingers);
}

bool PlacementController::cbPointerPinchUpdate(void* userData, std::uint32_t timeMs, double dx, double dy, double scale,
                                               double rotation)
{
    return static_cast<PlacementController*>(userData)->handlePointerPinchUpdate(timeMs, dx, dy, scale, rotation);
}

bool PlacementController::cbPointerPinchEnd(void* userData, std::uint32_t timeMs, bool cancelled)
{
    return static_cast<PlacementController*>(userData)->handlePointerPinchEnd(timeMs, cancelled);
}

bool PlacementController::cbPointerHoldBegin(void* userData, std::uint32_t timeMs, std::uint32_t fingers)
{
    return static_cast<PlacementController*>(userData)->handlePointerHoldBegin(timeMs, fingers);
}

bool PlacementController::cbPointerHoldEnd(void* userData, std::uint32_t timeMs, bool cancelled)
{
    return static_cast<PlacementController*>(userData)->handlePointerHoldEnd(timeMs, cancelled);
}

void PlacementController::cbPointerGestureCancelled(void* userData, std::uint32_t timeMs)
{
    static_cast<PlacementController*>(userData)->handlePointerGestureCancelled(timeMs);
}

// ── Instance event handlers ──────────────────────────────────────────────────

void PlacementController::reportPixelSize(const OutputHot& hot, const OutputCold& cold)
{
    if (!m_runtime || !m_runtime->screenManager()) {
        return;
    }
    QSize size = hot.enabled ? QSize(hot.pixelWidth, hot.pixelHeight) : QSize();
    if (hot.transform % 2 != 0) {
        size.transpose(); // The rules mean the screen as the user sees it.
    }
    m_runtime->screenManager()->setCompositorPixelSize(utf8ToQString(cold.name), size);
}

void PlacementController::handleOutputAdded(OutputId id, const OutputHot& hot, const OutputCold& cold)
{
    m_layoutModes.clear();
    m_stripCrops.reset();
    reportPixelSize(hot, cold);
    if (m_screenSource) {
        m_screenSource->onOutputAdded(id, hot, cold);
    }
    if (m_runtime && m_runtime->screenManager()) {
        const QString name = utf8ToQString(cold.name);
        const RectI workRect = hot.workArea();
        m_runtime->screenManager()->setCompositorAvailableGeometry(
            name, QRect(workRect.x, workRect.y, workRect.width, workRect.height));
    }
    if (m_overlayManager) {
        m_overlayManager->onOutputChanged(id);
    }
    m_host.notifyOutputsChanged();
    reportScreenDesktops();
    if (m_compositor && hot.enabled) {
        noteShownWorkspaces();
        handleSplitChanged(screenIdForOutput(id));
        reapplyLayoutModes();
        // The windows of an output that comes back go there after this call.
        QMetaObject::invokeMethod(this, &PlacementController::handleWindowsOnNewOutput, Qt::QueuedConnection);
    }
    Q_EMIT outputAdded(id);
}

void PlacementController::handleOutputUpdated(OutputId id, const OutputHot& hot, const OutputCold& cold)
{
    m_layoutModes.clear();
    m_stripCrops.reset();
    if (!hot.enabled) {
        if (id == m_gestureOutput) {
            cancelActiveTouchpadGesture();
        }
        if (const QString screenId = m_screenSource ? m_screenSource->identifierForOutput(id) : QString();
            !screenId.isEmpty()) {
            capturePlacesOnOutput(id);
            m_screensThatAreOff.insert_or_assign(id.raw, screenId);
        }
    } else {
        m_screensThatAreOff.erase(id.raw);
    }
    // The engine takes the size of a new output together with it. It lays out at once for a new size of an output that
    // it knows, so that one has its new area first.
    const bool isKnown = hot.enabled && m_screenSource && !m_screenSource->identifierForOutput(id).isEmpty();
    const auto pixelSizeNow = [this, id]() -> std::optional<QSize> {
        return m_runtime && m_runtime->screenManager() ? m_runtime->screenManager()->pixelSize(screenIdForOutput(id))
                                                       : std::nullopt;
    };
    const std::optional<QSize> sizeBefore = isKnown ? pixelSizeNow() : std::nullopt;
    if (!isKnown) {
        reportPixelSize(hot, cold);
    }
    if (m_screenSource) {
        m_screenSource->onOutputUpdated(id, hot, cold);
    }
    const QString name = utf8ToQString(cold.name);
    if (m_runtime && m_runtime->screenManager()) {
        if (hot.enabled) {
            const RectI workRect = hot.workArea();
            m_runtime->screenManager()->setCompositorAvailableGeometry(
                name, QRect(workRect.x, workRect.y, workRect.width, workRect.height));
        } else {
            m_runtime->screenManager()->setCompositorAvailableGeometry(name, QRect());
        }
    }
    if (isKnown) {
        reportPixelSize(hot, cold);
        forgetStripsOfMovedParts(id);
    }
    m_compositor->noteStripChange(id);
    if (hot.enabled && m_panelSource) {
        m_panelSource->notifyOutputOffsetsChanged(name);
    }
    if (m_overlayManager) {
        m_overlayManager->onOutputChanged(id);
    }
    m_host.notifyOutputsChanged();
    // The engine forgets the workspace of an output that is off.
    reportScreenDesktops();
    if (!hot.enabled) {
        m_outputsWithModes.erase(id.raw);
    } else {
        reapplyLayoutModes();
    }
    if (!isKnown) {
        // The windows go to an output that comes on after this call.
        QMetaObject::invokeMethod(this, &PlacementController::handleWindowsOnNewOutput, Qt::QueuedConnection);
    } else if (pixelSizeNow() != sizeBefore) {
        reevaluateAllWindowRules();
    } else {
        // The divider of a split output can move over a window that stays, for example with a new scale.
        const QSet<std::uint64_t> views = m_liveViews;
        for (const std::uint64_t raw : views) {
            if (m_liveViews.contains(raw) && m_ruleScreens.value(raw) != engineScreenForView(ViewId{raw})) {
                evaluateWindowRules(ViewId{raw}, /*isInitialOpen=*/false);
            }
        }
    }
    Q_EMIT outputChanged(id);
}

void PlacementController::handleOutputWorkAreaChanged(OutputId id, const OutputHot& hot, const OutputCold& cold)
{
    const QString name = utf8ToQString(cold.name);
    if (m_runtime && m_runtime->screenManager() && hot.enabled) {
        const RectI workRect = hot.workArea();
        m_runtime->screenManager()->setCompositorAvailableGeometry(
            name, QRect(workRect.x, workRect.y, workRect.width, workRect.height));
    }
    if (m_panelSource) {
        m_panelSource->notifyOutputOffsetsChanged(name);
    }
    if (m_overlayManager) {
        m_overlayManager->onOutputChanged(id);
    }
    m_host.notifyOutputsChanged();
    Q_EMIT outputChanged(id);
}

void PlacementController::handleOutputAboutToBeRemoved(OutputId id)
{
    const OutputCold* const cold = m_compositor ? m_compositor->outputs().cold(id) : nullptr;
    m_leavingOutputName = cold ? utf8ToQString(cold->name) : QString();
    if (id == m_gestureOutput) {
        cancelActiveTouchpadGesture();
    }
    capturePlacesOnOutput(id);
    m_screensThatAreOff.erase(id.raw);
}

void PlacementController::capturePlacesOnOutput(OutputId id)
{
    if (!m_screenChangeHandler || !m_compositor) {
        return;
    }
    QString screenId;
    if (m_screenSource) {
        screenId = m_screenSource->identifierForOutput(id);
    }
    if (const auto it = m_screensThatAreOff.find(id.raw); screenId.isEmpty() && it != m_screensThatAreOff.end()) {
        screenId = it->second;
    }
    if (screenId.isEmpty()) {
        if (const OutputCold* const oc = m_compositor->outputs().cold(id)) {
            screenId = PhosphorScreens::ScreenIdentity::idForName(utf8ToQString(oc->name));
        }
    }
    if (!screenId.isEmpty()) {
        m_screenChangeHandler->captureEvacuees(PhosphorHost::toOutputId(id), screenId);
    }
}

void PlacementController::handleOutputRemoved(OutputId id)
{
    m_layoutModes.clear();
    m_stripCrops.reset();
    m_outputsWithModes.erase(id.raw);
    m_shownWorkspaces.erase(id.raw);
    if (m_screenSource) {
        m_screenSource->onOutputRemoved(id);
    }
    syncLiveViewScreens();
    reevaluateAllWindowRules(); // The windows have their new output already.
    if (m_runtime) {
        // The engine knows no change of the screens when the output was off.
        Q_EMIT m_runtime->windowTracker()->waitingWindowsChanged();
    }
    if (m_overlayManager) {
        m_overlayManager->onOutputRemoved(id);
    }
    m_host.notifyOutputRemoved(id);
    m_outputNameTexts.erase(id);
    Q_EMIT outputRemoved(id, std::exchange(m_leavingOutputName, {}));
}

bool PlacementController::isDialogOrChild(ViewId id) const
{
    const ViewHot* const vh = m_compositor->views().hot(id);
    if (!vh) {
        return true;
    }
    const XdgToplevelHot* const tl = m_compositor->xdgToplevels().hot(vh->toplevel);
    const bool hasParent =
        tl && (m_compositor->xdgToplevels().alive(tl->parent) || m_compositor->xdgToplevels().alive(tl->foreignParent));
    return hasParent || vh->isSecondaryXwayland || m_compositor->isEffectiveDialog(vh->toplevel);
}

bool PlacementController::isLeftOutOfZones(ViewId id) const
{
    const ViewHot* const vh = m_compositor->views().hot(id);
    if (!vh) {
        return true;
    }
    // A layer that a window rule gives does not count.
    const auto ownLayer = m_preRuleLayers.constFind(id.raw);
    const bool isKeptAbove = ownLayer != m_preRuleLayers.cend() ? ownLayer->keepAbove : vh->keepAbove;
    return isKeptAbove || isDialogOrChild(id);
}

bool PlacementController::canAskForPlace(ViewId id) const
{
    const ViewHot* const vh = m_compositor && m_runtime ? m_compositor->views().hot(id) : nullptr;
    const ViewCold* const vc = m_compositor ? m_compositor->views().cold(id) : nullptr;
    if (!vh || !vc || vc->appId.empty() || !m_runtime->snapService() || !m_runtime->windowTracker()
        || engineScreenForView(id).isEmpty()) {
        return false;
    }
    return !vh->floating && !vh->minimized && !vh->hasRestoredFreePlace && !vh->tabGroup.isValid()
        && !isLeftOutOfZones(id) && !m_compositor->isViewFullscreen(id) && !m_compositor->isRuleShieldedView(id);
}

PhosphorRules::ResolvedActions PlacementController::rulesForOpening(ViewId id) const
{
    PhosphorRules::WindowQuery query = buildWindowQuery(id);
    const ViewHot* const vh = m_compositor->views().hot(id);
    const auto* const layouts = m_runtime->layoutManager();
    query.screenId = engineScreenForView(id);
    if (vh && layouts && !query.screenId.isEmpty()) {
        const auto position =
            static_cast<int>(m_compositor->workspacePosition(m_compositor->activeWorkspaceForOutput(vh->output)));
        query.registeredValues.insert(PhosphorEngineRules::MatchField::ActiveLayout,
                                      layouts->assignmentIdForScreen(query.screenId, position, QString()));
        layouts->stampScreenShape(query, query.screenId);
    }
    // The other facts of the window are those of publishViewMetadata(). The engine knows no more when it opens.
    if (query.appId && query.appId->isEmpty()) {
        query.appId.reset();
    }
    query.desktopFile = query.appId;
    query.windowClass.reset();
    query.captionNormal.reset();
    query.hasDecoration.reset();
    // A window has no size before its first frame, and its title can come later. The engine then knows none.
    if (query.width <= 0) {
        query.width.reset();
    }
    if (query.height <= 0) {
        query.height.reset();
    }
    if (query.title && query.title->isEmpty()) {
        query.title.reset();
    }
    if (vh) {
        query.keepAbove = vh->keepAbove;
        query.keepBelow = vh->keepBelow;
        query.virtualDesktop = std::max(1, static_cast<int>(m_compositor->workspacePosition(vh->workspace)));
    }
    // The engine takes no route from a rule that names a fact it does not have when the window opens.
    using PhosphorEngineRules::MatchField::IsFloating;
    using PhosphorEngineRules::MatchField::IsSnapped;
    using PhosphorEngineRules::MatchField::IsTiled;
    static const QSet<PhosphorRules::Field> unknown{PhosphorEngineRules::MatchField::Mode,
                                                    PhosphorEngineRules::MatchField::TiledWindowCount};
    using PhosphorRules::Field;
    const QSet<Field> unknownWhenNegated = unknownFacts(query)
        + QSet<Field>{Field::WindowClass, IsFloating, IsSnapped, PhosphorEngineRules::MatchField::Zone, IsTiled};
    return m_openingEvaluator.resolveFiltered(query, [&unknownWhenNegated](const PhosphorRules::Rule& rule) {
        return !rule.match.referencesAnyField(unknown) && !rule.match.negatesAnyField(unknownWhenNegated);
    });
}

QString PlacementController::screenOfScreenRule(const PhosphorRules::ResolvedActions& rules) const
{
    const auto route = rules.slot(QString(PhosphorEngineRules::ActionSlot::RouteScreen));
    const QString named = route
        ? route->params.value(QString(PhosphorEngineRules::ActionParam::TargetScreenId)).toString().trimmed()
        : QString();
    const OutputId output = outputIdForScreenId(named);
    if (!output.isValid()) {
        return {};
    }
    const QString whole = screenIdForOutput(output);
    const QString part = PhosphorIdentity::VirtualScreenId::onOutput(named, whole);
    return partsOf(output).contains(part) ? part : whole;
}

bool PlacementController::waitsForAppId(ViewId id) const
{
    const ViewCold* const vc = m_compositor->views().cold(id);
    if (!vc || !vc->appId.empty()) {
        return false;
    }
    using PhosphorRules::Field;
    namespace Action = PhosphorEngineRules::ActionType;
    static const QSet<Field> names{Field::AppId, Field::DesktopFile};
    // The engine takes these only when it opens the window.
    static const QSet<QString> openActions{QString(Action::RouteToScreen),    QString(Action::RouteToDesktop),
                                           QString(Action::RouteToWorkspace), QString(Action::Float),
                                           QString(Action::Exclude),          QString(Action::ExcludePlacement),
                                           QString(Action::OpenColumnWidth),  QString(Action::OpenColumnPlacement),
                                           QString(Action::OpenWindowHeight), QString(Action::OpenTabbed),
                                           QString(Action::OpenTabGroup),     QString(Action::OpenMaximized),
                                           QString(Action::OpenFocused)};
    return std::ranges::any_of(m_ruleSet.rules(), [](const PhosphorRules::Rule& rule) {
        return rule.enabled && rule.match.referencesAnyField(names)
            && std::ranges::any_of(rule.actions, [](const PhosphorRules::RuleAction& action) {
                   return openActions.contains(action.type);
               });
    });
}

bool PlacementController::isOnScreen(const QString& current, const QString& screenId)
{
    return current == screenId
        || (!PhosphorIdentity::VirtualScreenId::isVirtual(screenId)
            && PhosphorIdentity::VirtualScreenId::samePhysical(current, screenId));
}

RectI PlacementController::carriedFrame(const RectI& frame, const QString& from, const QString& to) const
{
    const auto areaOf = [this](const QString& screenId) {
        if (PhosphorIdentity::VirtualScreenId::isVirtual(screenId)) {
            return m_runtime->screenManager()->screenAvailableGeometry(screenId);
        }
        const OutputHot* const output = m_compositor->outputs().hot(outputIdForScreenId(screenId));
        const RectI area = output ? output->workArea() : RectI{};
        return QRect(area.x, area.y, area.width, area.height);
    };
    const QRect source = areaOf(from);
    const QRect target = areaOf(to);
    if (frame.isEmpty() || source.isEmpty() || target.isEmpty()) {
        return {};
    }
    const QRect carried = PhosphorEngine::GeometryUtils::carryRectOntoArea(
        QRect(frame.x, frame.y, frame.width, frame.height), source, target);
    return RectI{carried.x(), carried.y(), carried.width(), carried.height()};
}

WorkspaceId PlacementController::workspaceOfRoute(ViewId id, const PhosphorRules::RuleAction& route)
{
    const auto param = [&](QLatin1StringView key) {
        return route.params.value(QString(key)).toString().trimmed();
    };
    const QString uuid = param(PhosphorEngineRules::ActionParam::TargetWorkspaceId);
    if (const WorkspaceId known = m_compositor->workspaceByUuid(uuid.toStdString()); known.isValid()) {
        return known;
    }
    const QString name = param(PhosphorEngineRules::ActionParam::TargetWorkspaceName);
    std::vector<WorkspaceId> found;
    for (const WorkspaceId workspace : m_compositor->orderedWorkspaces()) {
        const WorkspaceCold* const wc = m_compositor->workspaces().cold(workspace);
        if (wc && !name.isEmpty() && utf8ToQString(wc->name).trimmed() == name) {
            found.push_back(workspace);
        }
    }
    if (found.size() > 1) {
        const ViewHot* const vh = m_compositor->views().hot(id);
        for (const OutputId output :
             {outputIdForScreenId(screenOfScreenRule(rulesForOpening(id))), vh ? vh->output : OutputId{}}) {
            const auto there = std::ranges::find_if(found, [&](WorkspaceId workspace) {
                return output.isValid() && m_compositor->workspaces().hot(workspace)->output == output;
            });
            if (there != found.end()) {
                return *there;
            }
        }
    }
    return found.empty() ? WorkspaceId{} : found.front();
}

QString PlacementController::screenOfRules(ViewId id)
{
    const ViewHot* const vh = m_compositor->views().hot(id);
    const PhosphorRules::ResolvedActions rules = rulesForOpening(id);
    const QString screenId = screenOfScreenRule(rules);
    const auto named = rules.slot(QString(PhosphorEngineRules::ActionSlot::RouteWorkspace));
    // A window on every workspace goes to none, so the output of the rule counts.
    if (!vh || screenId.isEmpty() || !named || vh->sticky
        || m_compositor->workspaceSwitchMode() != WorkspaceSwitchMode::PerOutput) {
        return screenId;
    }
    const WorkspaceHot* const wh = m_compositor->workspaces().hot(workspaceOfRoute(id, *named));
    const bool isPartThere =
        wh && PhosphorIdentity::VirtualScreenId::isVirtual(screenId) && outputIdForScreenId(screenId) == wh->output;
    return !wh || isPartThere ? screenId : QString();
}

int PlacementController::routeToWorkspace(const QString& windowId, const PhosphorRules::RuleAction& route,
                                          QString* screenId)
{
    const ViewId id = resolveViewByWindowId(windowId);
    const ViewHot* const vh = m_compositor ? m_compositor->views().hot(id) : nullptr;
    const WorkspaceId workspace =
        vh && !m_compositor->isRuleShieldedView(id) ? workspaceOfRoute(id, route) : WorkspaceId{};
    if (!workspace.isValid()) {
        return 0;
    }
    if (isDialogOrChild(id)) {
        return -1; // It stays with its parent, and no other route counts.
    }
    const int position = static_cast<int>(m_compositor->workspacePosition(workspace));
    if (vh->sticky) {
        return position; // The window is on each workspace already.
    }
    // The caller moves the window to the output of a rule.
    QString ruled = screenOfRules(id);
    if (ruled.isEmpty() && m_compositor->workspaceSwitchMode() == WorkspaceSwitchMode::PerOutput) {
        ruled = screenIdForOutput(m_compositor->workspaces().hot(workspace)->output);
    }
    if (!ruled.isEmpty() && screenId) {
        *screenId = ruled;
    }
    const QScopedValueRollback<bool> suppress(m_suppressUserOrderTracking, true);
    (void)m_compositor->moveViewToWorkspace(m_compositor->shownTabFor(id), workspace);
    return position;
}

void PlacementController::routeByRules(ViewId id)
{
    const ViewCold* const vc = m_compositor->views().cold(id);
    const ViewHot* const vh = m_compositor->views().hot(id);
    const QString screenId = engineScreenForView(id);
    if (!vh || !vc || vc->appId.empty() || vh->tabGroup.isValid() || screenId.isEmpty() || isDialogOrChild(id)
        || m_compositor->isRuleShieldedView(id)) {
        return;
    }
    const QString windowId = canonicalIdForView(id);
    const QString ruled = screenOfRules(id);
    const RectI frame = m_compositor->viewFrameGeometry(id);
    // The window keeps its place on the whole output, or in the part when the rule names one.
    const QString source =
        PhosphorIdentity::VirtualScreenId::isVirtual(ruled) ? screenId : screenIdForOutput(vh->output);
    (void)m_runtime->windowTracker()->applyOpenDesktopRouting(windowId, screenId);
    m_runtime->windowTracker()->clearOpenWorkspaceRoute(windowId);
    const OutputId output = outputIdForScreenId(ruled);
    const ViewHot* const live = m_compositor->views().hot(id);
    if (!live || !output.isValid() || isOnScreen(screenId, ruled)) {
        return; // A window that is there already keeps its place.
    }
    const bool isInState = m_compositor->isViewFullscreen(id) || m_compositor->isViewMaximized(id);
    if (live->output != output) {
        // The engine hears of the window when it opens there, and not of a move.
        const QScopedValueRollback<bool> suppress(m_suppressUserOrderTracking, true);
        m_pendingEngineScreen.insert(id.raw, screenIdForOutput(output));
        (void)m_compositor->moveViewToOutput(id, output);
        m_pendingEngineScreen.remove(id.raw);
    }
    if (const RectI carried = isInState ? RectI{} : carriedFrame(frame, source, ruled); !carried.isEmpty()) {
        (void)m_compositor->placeOpeningView(id, m_compositor->frameToContentGeometry(id, carried));
    }
}

void PlacementController::endOpenRouting(ViewId id)
{
    auto* const windows = m_runtime ? m_runtime->windowTracker() : nullptr;
    const ViewCold* const vc = m_compositor ? m_compositor->views().cold(id) : nullptr;
    if (!windows || !vc) {
        return;
    }
    m_waitingRules.remove(id.raw);
    windows->endOpenRouting(canonicalIdForView(*vc));
}

PlacementController::RulePlace PlacementController::rulePlaceFor(ViewId id) const
{
    const ViewId shown = m_compositor->shownTabFor(id);
    const ViewHot* const vh = m_compositor->views().hot(shown);
    return {screenIdForView(shown), vh ? vh->workspace : WorkspaceId{}};
}

void PlacementController::endWaitingRules(ViewId id)
{
    if (m_waitingRules.isEmpty()) {
        return;
    }
    const ViewHot* const vh = m_compositor ? m_compositor->views().hot(id) : nullptr;
    const TabGroupCold* const group = vh ? m_compositor->tabGroups().cold(vh->tabGroup) : nullptr;
    for (const ViewId tab : group ? group->views : std::vector<ViewId>{id}) {
        if (m_waitingRules.contains(tab.raw)) {
            endOpenRouting(tab);
        }
    }
}

void PlacementController::updateWaitingRules(ViewId id)
{
    if (m_waitingRules.isEmpty() || !m_compositor) {
        return;
    }
    const ViewHot* const vh = m_compositor->views().hot(id);
    const TabGroupCold* const group = vh ? m_compositor->tabGroups().cold(vh->tabGroup) : nullptr;
    const bool isMoved = !isMovedByItsOutputOrState(id);
    for (const ViewId tab : group ? group->views : std::vector<ViewId>{id}) {
        const auto waiting = m_waitingRules.find(tab.raw);
        const RulePlace now = rulePlaceFor(tab);
        if (waiting == m_waitingRules.end() || now.screen.isEmpty() || now == *waiting) {
            continue;
        }
        if (isMoved && !waiting->screen.isEmpty()) {
            endOpenRouting(tab);
        } else {
            *waiting = now;
        }
    }
}

bool PlacementController::isMovedByItsOutputOrState(ViewId id) const
{
    if (m_compositor->isMovingViewsForOutput()) {
        return true;
    }
    // The report of a new state comes after the new place. A group has the state of the tab that shows.
    const ViewId shown = m_compositor->shownTabFor(id);
    const auto reported = m_reportedFrames.constFind(tileHolderFor(id).raw);
    return reported != m_reportedFrames.cend()
        && reported->fillsOutput != (m_compositor->isViewMaximized(shown) || m_compositor->isViewFullscreen(shown));
}

PlacementController::OpeningPlace PlacementController::askForPlace(ViewId id)
{
    using PhosphorEngine::WindowPlacement;
    auto* const windows = m_runtime->windowTracker();
    const ViewHot* const vh = m_compositor->views().hot(id);
    const QString windowId = canonicalIdForView(id);
    const QString screenId = engineScreenForView(id);
    const OutputId outputBefore = vh->output;
    const bool isMaximized = m_compositor->isViewMaximized(id);
    OpeningPlace place{.view = id, .workspaceBefore = vh->workspace};
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
    bool shouldSnap = false;
    const QScopedValueRollback<OpeningPlace*> guard(m_askedPlace, &place);
    // A rule can ask for the workspace of the window, so the rules answer before the engine moves it.
    const RectI frameBefore = m_compositor->viewFrameGeometry(id);
    const PhosphorRules::ResolvedActions rules = rulesForOpening(id);
    const QString ruledScreen = screenOfRules(id);
    const auto named = rules.slot(QString(PhosphorEngineRules::ActionSlot::RouteWorkspace));
    const bool hasNamedWorkspace = named && workspaceOfRoute(id, *named).isValid();
    const auto takeScreenOfRules = [&] {
        const OutputId output = outputIdForScreenId(ruledScreen);
        if (!output.isValid() || isOnScreen(screenId, ruledScreen)) {
            return;
        }
        place.output = output;
        const bool isPart = PhosphorIdentity::VirtualScreenId::isVirtual(ruledScreen);
        const RectI& saved = place.frame;
        const bool isSaved = place.isFloating && place.hasRecordOfFloat && !saved.isEmpty();
        const bool isThere = isSaved && !place.isSizeOnly && m_compositor->outputForFrame(saved) == output
            && (!isPart
                || m_runtime->screenManager()->virtualScreenAt(
                       QRect(saved.x, saved.y, saved.width, saved.height).center(), screenIdForOutput(output))
                    == ruledScreen);
        if (!isThere) {
            RectI own = frameBefore;
            if (isSaved) {
                own.width = saved.width;
                own.height = saved.height;
            }
            place.frame = carriedFrame(own, isPart ? screenId : screenIdForOutput(outputBefore), ruledScreen);
        }
        place.isSizeOnly = false;
        place.isOnlyOutput = isMaximized && !place.frame.isEmpty();
    };
    if (const auto* const snap = windows->snapEngine(); snap && snap->isWindowExcluded(windowId, screenId)) {
        // The engine gives the record of the app to a window before it looks at the size. So a splash that is too small
        // for a zone would take the place of the main window. Only the rules for a workspace and an output count here.
        (void)windows->applyOpenDesktopRouting(windowId, screenId);
        windows->clearOpenWorkspaceRoute(windowId);
        // The route of the engine makes a tile of each window where the other output tiles, also of this one.
        takeScreenOfRules();
        return place;
    }
    auto& records = windows->service()->placementStore();
    const QList<WindowPlacement> before = records.records();
    m_runtime->snapService()->resolveWindowRestore(windowId, screenId, vh->sticky,
                                                   static_cast<int>(PhosphorEngine::RestoreReason::Open), x, y, width,
                                                   height, shouldSnap);
    if (shouldSnap && width > 0 && height > 0) {
        place.frame = RectI{x, y, width, height};
        place.output = m_compositor->outputForFrame(place.frame);
        place.isZone = true;
        place.isSizeOnly = false;
        place.isFloating = false;
        // The engine gives the record a new name when another window takes it.
        const auto taken = std::ranges::find_if(before, [&](const WindowPlacement& record) {
            return record.windowId != windowId && !records.peekExact(record.windowId);
        });
        if (taken != before.cend()) {
            place.takenRecord = *taken;
        }
        return place;
    }
    // The frame of now is the one of the state. The client chooses its size when the window leaves it.
    place.isOnlyOutput = isMaximized && place.hasOwnSize && !place.frame.isEmpty();
    if (place.hasOwnSize && !isMaximized && !place.frame.isEmpty()) {
        // The engine carries a window to the output of a rule with the size of an earlier window of the app. It gives
        // no part of the output.
        const bool isPartOfRule = PhosphorIdentity::VirtualScreenId::isVirtual(ruledScreen)
            && outputIdForScreenId(ruledScreen) == place.output;
        const QString from = isPartOfRule ? screenId : screenIdForOutput(outputBefore);
        const QString to = isPartOfRule ? ruledScreen : screenIdForOutput(place.output);
        if (const RectI carried =
                isPartOfRule && isOnScreen(screenId, ruledScreen) ? frameBefore : carriedFrame(frameBefore, from, to);
            !carried.isEmpty()) {
            place.frame = carried;
        }
    }
    if (hasNamedWorkspace) {
        // The engine gives no output beside a workspace with a name, and here such a workspace can show on all of them.
        takeScreenOfRules();
    }
    // Unlike for a route, a rule for a float can name the mode.
    if (place.isFloating && !place.hasRecordOfFloat
        && !resolveByKnownFacts(m_verdictEvaluator, buildWindowQuery(id))
                .slot(QString(PhosphorEngineRules::ActionSlot::Float))) {
        // The engine has only zones and floats, so a window without a zone is a float for it. Here such a window is
        // free, and it becomes a tile when the workspace begins to tile.
        place.isFloating = false;
        if (auto* const snap = windows->snapEngine()) {
            snap->releaseWindowOffScreen(windowId, QString());
        }
        (void)windows->relayWindowFloatingChanged(windowId, false, screenId);
        dropRecordOfFreeWindow(windowId);
    }
    return place;
}

void PlacementController::dropRecordOfFreeWindow(const QString& windowId)
{
    using PhosphorEngine::WindowPlacement;
    auto& records = m_runtime->windowTracker()->service()->placementStore();
    const auto record = records.peekExact(windowId);
    if (record && record->slotFor(WindowPlacement::snapEngineId()).state == WindowPlacement::stateFloating()) {
        (void)records.releaseEngineSlot(windowId, WindowPlacement::snapEngineId());
    }
}

RectI PlacementController::handleViewOpening(ViewId id)
{
    if (!m_running || !canAskForPlace(id) || isManagedScreen(engineScreenForView(id))) {
        return {};
    }
    const ViewSizeHints hints = m_compositor->effectiveViewSizeHints(id);
    if (hints.maxWidth > 0 && hints.minWidth == hints.maxWidth && hints.maxHeight > 0
        && hints.minHeight == hints.maxHeight) {
        // A window of a fixed size can be a splash that the engine leaves out for its size. The map knows the size.
        return {};
    }
    if (resolveByKnownFacts(m_verdictEvaluator, buildWindowQuery(id))
            .slot(QString(PhosphorEngineRules::ActionSlot::OpenFullscreen))
        || rulesForOpening(id).slot(QString(PhosphorEngineRules::ActionSlot::RouteScreen))) {
        // The map asks. Then the window has its state, and the engine knows the frame that goes to the other output.
        return {};
    }
    if (!m_openingPlaces.contains(id.raw)) {
        publishViewMetadata(id);
        forgetClosedWindows(id);
        m_openingPlaces.insert(id.raw, askForPlace(id));
    }
    const OpeningPlace place = m_openingPlaces.value(id.raw);
    if (place.frame.isEmpty() || place.isSizeOnly || (place.isZone && ownFrameOf(id).isEmpty())) {
        // The client has to choose its size once, or the window has none of its own when it leaves the zone.
        return {};
    }
    if (place.isFloating) {
        (void)m_compositor->setViewFloating(id, true);
    }
    m_compositor->setViewZoneFrame(id, place.isZone, /*fits=*/false);
    const RectI content = m_compositor->frameToContentGeometry(id, place.frame);
    m_openingPlaces[id.raw].zoneContent = content;
    return clampRectToSizeHints(content, m_compositor->effectiveViewSizeHints(id));
}

void PlacementController::giveBackPlace(const OpeningPlace& place)
{
    auto* const service = m_runtime->windowTracker()->service();
    const QString windowId = canonicalIdForView(place.view);
    if (auto* const snap = m_runtime->windowTracker()->snapEngine()) {
        // The release forgets the zone that the user chose last, when it is the one of this window. The engine keeps
        // it for each screen and desktop, and one for all of them after a start.
        struct LastUsed
        {
            PhosphorSnapEngine::SnapState* state;
            quint64 order;
            QString zone;
            QString screen;
            QString appClass;
            int desktop;
        };
        std::vector<LastUsed> before;
        const auto states = snap->allSnapStates();
        for (auto* const state : states) {
            if (!state->lastUsedZoneId().isEmpty()) {
                before.push_back({state, state->lastUsedSeq(), state->lastUsedZoneId(), state->lastUsedScreenId(),
                                  state->lastUsedZoneClass(), state->lastUsedDesktop()});
            }
        }
        snap->releaseWindowOffScreen(windowId, QString());
        if (std::ranges::any_of(before, [](const LastUsed& last) {
                return last.state->lastUsedZoneId().isEmpty();
            })) {
            // The engine saves the newest one, so all go back in their order.
            std::ranges::sort(before, {}, &LastUsed::order);
            for (const LastUsed& last : before) {
                last.state->restoreLastUsedZone(last.zone, last.screen, last.appClass, last.desktop);
            }
            service->markLastUsedZoneDirty();
        }
    }
    auto& records = service->placementStore();
    (void)records.clear(windowId);
    if (place.takenRecord) {
        (void)records.record(*place.takenRecord);
    }
    service->markDirty(PhosphorPlacement::WindowTrackingService::DirtyWindowPlacements);
}

PlacementController::OpeningPlace PlacementController::refreshedPlace(OpeningPlace place)
{
    if (const ViewHot* const vh = m_compositor->views().hot(place.view);
        vh && vh->workspace != place.workspaceBefore && isDialogOrChild(place.view)) {
        // The client gave the window a parent after its first configure. A dialog stays with its parent.
        const QScopedValueRollback<bool> suppress(m_suppressUserOrderTracking, true);
        (void)m_compositor->moveViewToWorkspace(place.view, place.workspaceBefore);
    }
    if (place.isZone) {
        auto* const windows = m_runtime->windowTracker();
        const QString windowId = canonicalIdForView(place.view);
        const ViewHot* const vh = m_compositor->views().hot(place.view);
        const bool isInState = m_compositor->isViewMaximized(place.view) || m_compositor->isViewFullscreen(place.view);
        const auto* const settings = m_runtime->settings();
        // The engine leaves out a window below a limit. A client that follows a small zone keeps it.
        const auto isTooSmallBesideZone = [&](const RectI& content) {
            const RectI frame = m_compositor->contentToFrameGeometry(place.view, content);
            const RectI zone = place.zoneContent.isEmpty()
                ? place.frame
                : m_compositor->contentToFrameGeometry(place.view, place.zoneContent);
            const auto isBelow = [](int drawnSize, int zoneSize, int limit) {
                return drawnSize < limit && zoneSize >= limit;
            };
            return isBelow(frame.width, zone.width, settings->minimumWindowWidth())
                || isBelow(frame.height, zone.height, settings->minimumWindowHeight());
        };
        const RectI drawn = vh ? m_compositor->committedFrameSize(*vh) : RectI{};
        if (!isInState && !drawn.isEmpty() && isTooSmallBesideZone(drawn)) {
            // The first configure came before the client told its size.
            giveBackPlace(place);
            const OutputHot* const output = m_compositor->outputs().hot(vh->output);
            const RectI area = output ? output->workArea() : RectI{};
            if (!area.isEmpty()) {
                const RectI frame = m_compositor->contentToFrameGeometry(place.view, drawn);
                const RectI centered{area.x + std::max(0, (area.width - frame.width) / 2),
                                     area.y + std::max(0, (area.height - frame.height) / 2), frame.width, frame.height};
                (void)m_compositor->placeOpeningView(place.view,
                                                     m_compositor->frameToContentGeometry(place.view, centered));
            }
        } else if (isLeftOutOfZones(place.view)) {
            // The client gave the window a parent after its first configure.
            giveBackPlace(place);
        }
        const auto* const service = windows->service();
        const QStringList zones = service->zonesForWindow(windowId);
        const QRect rect =
            zones.isEmpty() ? QRect() : service->resolveZoneGeometry(zones, service->screenForWindow(windowId));
        place.frame = rect.isValid() ? RectI{rect.x(), rect.y(), rect.width(), rect.height()} : RectI{};
    }
    if (place.isSizeOnly || place.frame.isEmpty()) {
        return place;
    }
    place.output = m_compositor->outputForFrame(place.frame);
    if (!place.output.isValid()) {
        place.frame = {};
    }
    return place;
}

void PlacementController::takeOpeningPlace(const OpeningPlace& place)
{
    const ViewId id = place.view;
    if (place.isFloating) {
        const QScopedValueRollback<ViewId> guard(m_placedFloat, id);
        applyEngineFloatingState(id, /*isFloating=*/true);
    }
    ViewHot* const vh = m_compositor->views().hot(id);
    if (!vh || place.frame.isEmpty()) {
        // The place can be gone since the first configure.
        updateZoneFrame(id, RectI{});
        return;
    }
    if (place.isSizeOnly) {
        restoreFreeSize(id, place.frame.width, place.frame.height);
        return;
    }
    if (place.isOnlyOutput) {
        const bool isElsewhere = place.output.isValid() && place.output != vh->output;
        updateZoneFrame(id, RectI{});
        if (isElsewhere) {
            const QScopedValueRollback<bool> suppress(m_suppressUserOrderTracking, true);
            (void)m_compositor->moveViewToOutput(id, place.output);
        }
        return;
    }
    const OutputId outputNow = vh->output;
    updateZoneFrame(id, place.frame);
    if (m_compositor->isViewMaximized(id) || m_compositor->isViewFullscreen(id)) {
        // The window keeps its area, and goes to its place when it leaves the state. A client can ask for fullscreen on
        // another output than the one of its place.
        const bool isFullscreen = m_compositor->isViewFullscreen(id);
        const OutputId shownOn = isFullscreen ? outputNow : place.output;
        const OutputHot* const output = m_compositor->outputs().hot(shownOn);
        const RectI area =
            output && isFullscreen ? output->logicalGeometry : restatedFrame(id, place.frame, place.output);
        const LayoutTransactionTarget target{id, m_compositor->frameToContentGeometry(id, area), /*resizing=*/false,
                                             place.frame, shownOn};
        recordEngineMoveTargets({target});
        (void)m_compositor->beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1));
        return;
    }
    vh->hasTileGeometry = place.isZone;
    const RectI content = clampRectToSizeHints(m_compositor->frameToContentGeometry(id, place.frame),
                                               m_compositor->effectiveViewSizeHints(id));
    const XdgToplevelHot* const tl = m_compositor->xdgToplevels().hot(vh->toplevel);
    if (tl && tl->lastConfiguredWidth == content.width && tl->lastConfiguredHeight == content.height
        && vh->geometry.x == content.x && vh->geometry.y == content.y) {
        return; // The first configure had this place, and the client can have chosen a size below it.
    }
    recordEngineMoveTargets({LayoutTransactionTarget{id, content, /*resizing=*/false, place.frame, place.output}});
    (void)m_compositor->placeOpeningView(id, content);
}

void PlacementController::handleViewMapped(ViewId id)
{
    const QScopedValueRollback<ViewId> openingGuard(m_openingView, id);
    m_liveViews.insert(id.raw);
    // Recorded for a view that never opens in an engine (a floating one). The open path below
    // takes the minimum again after the window rules, which can change the decorations.
    (void)minSizeForEngines(id);
    if (const ViewHot* const vh = m_compositor ? m_compositor->views().hot(id) : nullptr; vh && vh->floating) {
        m_floatingViews.insert(id.raw);
    }
    if (const QString mappedScreen = screenIdForView(id); !mappedScreen.isEmpty()) {
        m_viewLastScreen.insert(id.raw, mappedScreen);
    } else {
        m_viewsWithoutScreen.insert(id.raw);
    }
    if (m_compositor && m_compositor->isViewFullscreen(id)) {
        m_fullscreenViews.insert(id.raw);
    }
    if (const ViewHot* const vh = m_compositor ? m_compositor->views().hot(id) : nullptr; vh && vh->minimized) {
        m_minimizedViews.insert(id.raw);
    }
    if (m_compositor && m_compositor->isViewMaximized(id)) {
        m_maximizedViews.insert(id.raw);
    }
    if (ViewHot* const vh = m_compositor ? m_compositor->views().hot(id) : nullptr; vh && !vh->floating
        && m_unmappedOwnFrames.contains(id.raw)
        && (m_compositor->isViewMaximized(id) || m_compositor->isViewFullscreen(id))) {
        // It had a tile before, and the geometry below the state is still the one of that tile.
        vh->hasTileGeometry = true;
    }
    publishViewMetadata(id);
    reportFloat(id);
    forgetClosedWindows();
    evaluateWindowRules(id, /*isInitialOpen=*/true);
    if (m_compositor && m_runtime && m_runtime->tilingService()) {
        const bool isAsked = m_openingPlaces.contains(id.raw);
        const QString ruled = screenOfRules(id);
        if (isAsked || canAskForPlace(id)) {
            storeOwnFrame(id);
            takeOpeningPlace(isAsked ? refreshedPlace(m_openingPlaces.take(id.raw)) : askForPlace(id));
        } else {
            routeByRules(id);
        }
        // Before the engine hears of the window, which can also be much later.
        if (m_compositor->views().alive(id)) {
            const QString screenId = engineScreenForView(id);
            const ViewCold* const vc = m_compositor->views().cold(id);
            // The rules did not count for a window without an app ID. A window that fills its output, or that is too
            // wide for the part of its rule, gets there at its first tile.
            const bool isBesideItsPart =
                PhosphorIdentity::VirtualScreenId::isVirtual(ruled) && !isOnScreen(screenId, ruled);
            if (!vc || vc->appId.empty() || screenId.isEmpty() || isBesideItsPart) {
                m_waitingRules.insert(id.raw, rulePlaceFor(id));
            } else {
                endOpenRouting(id);
            }
        }
        // The place can send a configure, and a client that is gone takes its view with it.
        const ViewHot* const vh = m_compositor->views().hot(id);
        const ViewCold* const vc = m_compositor->views().cold(id);
        // A maximized window has a column on a strip. The rules count at its first tile, which can wait for the app ID.
        const bool isKeptOut = m_compositor->isViewMaximized(id)
            && (waitsForAppId(id) || !m_tilingHandler || !m_tilingHandler->isScrollingScreen(engineScreenForView(id)));
        if (vh && vc && !vh->floating && !vh->minimized && !isKeptOut && !m_compositor->isViewFullscreen(id)) {
            const bool isEffectiveDialog = m_compositor->isEffectiveDialog(vh->toplevel);
            const QString canonicalId = canonicalIdForView(*vc);
            const QString screenId = engineScreenForView(id);
            if (!screenId.isEmpty() && !isEffectiveDialog) {
                const QSize minSz = minSizeForEngines(id);
                storeOwnFrame(id);
                if (m_tilingHandler && m_tilingHandler->isManagedScreen(screenId)) {
                    (void)m_tilingHandler->notifyWindowOpened(canonicalId, screenId, minSz, /*focusEligible=*/true);
                    syncTiledStates();
                } else {
                    m_runtime->tilingService()->windowOpened(canonicalId, screenId, minSz.width(), minSz.height());
                    if (auto* const service = m_runtime->windowTracker()->service();
                        service->zonesForWindow(canonicalId).isEmpty()) {
                        // Where nothing tiles, the open takes any record of the app. A window that has no zone does not
                        // need it: an X11 dialog, or one that has its place from the session of its client. So the zone
                        // stays for the window that had it.
                        service->placementStore().releaseOpenClaim(canonicalId);
                    }
                }
                dropUsedRecord();
            }
        }
    }
    takeChoiceOfEngine(id);
    if (m_liveViews.contains(id.raw) && !m_refusedFloats.contains(id.raw)) {
        // The session of the client can have the float.
        holdUnknownFloat(id);
        if (m_refusedFloats.contains(id.raw)) {
            reportRefusedFloat(id);
        }
    }
    if (const ViewHot* const vh = m_compositor ? m_compositor->views().hot(id) : nullptr;
        vh && vh->floating && vh->floatsWithoutChoice) {
        // Tiling can have started while the window was not mapped.
        announceOpenWindows({engineScreenForView(id)});
    }
    // A window that opens without a place can get its first tile later.
    queueFreeFrame(id, /*isFromUser=*/false);
    m_host.notifyWindowAdded(id);
    Q_EMIT viewOpened(id);
}

void PlacementController::forgetClosedWindows(ViewId opening)
{
    if (m_forgotClosedWindows || !m_runtime || !m_runtime->windowTracker()) {
        return;
    }
    // Before the engines place the window, because the engine can release a place on another screen than the frame.
    QStringList open;
    for (const std::uint64_t raw : std::as_const(m_liveViews)) {
        if (const QString windowId = canonicalIdForView(ViewId{raw}); !windowId.isEmpty()) {
            open.append(windowId);
        }
    }
    if (opening.isValid()) {
        open.append(canonicalIdForView(opening));
    }
    if (open.isEmpty()) {
        return;
    }
    m_forgotClosedWindows = true;
    m_runtime->windowTracker()->pruneStaleWindows(open);
}

void PlacementController::handleViewUnmapped(ViewId id)
{
    if (!m_liveViews.contains(id.raw)) {
        const OpeningPlace place = m_openingPlaces.take(id.raw);
        if (place.view.isValid() && m_runtime && m_runtime->windowTracker()) {
            // The window closes before it showed. The next one gets its place.
            const QString windowId = canonicalIdForView(id);
            m_runtime->windowTracker()->windowClosed(windowId, engineScreenForView(id));
            if (!place.isZone && !place.isFloating) {
                dropRecordOfFreeWindow(windowId);
            }
        }
        return;
    }
    const ViewHot* const closing = m_compositor ? m_compositor->views().hot(id) : nullptr;
    // A float that the user did not choose ends with the window.
    const bool isFree = closing && (closing->floating ? closing->floatsWithoutChoice : !enginePlaceFor(id).isHeld);
    keepFrameForRemap(id);
    m_liveViews.remove(id.raw);
    m_viewLastScreen.remove(id.raw);
    m_viewsWithoutScreen.remove(id.raw);
    m_waitingRules.remove(id.raw);
    m_ruleScreens.remove(id.raw);
    m_reportedFrames.remove(id.raw);
    m_skippedTiles.remove(id.raw);
    m_reportedMinSizes.remove(id.raw);
    if (m_pendingOutputMoves.contains(id.raw)) {
        ViewId survivor;
        if (closing && closing->tabGroup.isValid()) {
            if (const TabGroupCold* const group = m_compositor->tabGroups().cold(closing->tabGroup)) {
                for (const ViewId tab : group->views) {
                    if (tab != id) {
                        if (const ViewHot* const tabVh = m_compositor->views().hot(tab); tabVh && tabVh->mapped) {
                            survivor = tab;
                            break;
                        }
                    }
                }
            }
        }
        if (!survivor.isValid() && m_compositor) {
            for (auto it = m_tileHolders.cbegin(); it != m_tileHolders.cend(); ++it) {
                if (it.value() == id.raw && it.key() != id.raw) {
                    const ViewId tab{it.key()};
                    if (const ViewHot* const tabVh = m_compositor->views().hot(tab); tabVh && tabVh->mapped) {
                        survivor = tab;
                        break;
                    }
                }
            }
        }
        if (survivor.isValid()) {
            transferPendingOutputMove(id, survivor);
        } else {
            m_pendingOutputMoves.remove(id.raw);
            m_placementOrderEpoch.remove(id.raw);
        }
    } else {
        m_placementOrderEpoch.remove(id.raw);
    }
    m_userCrossedFromDuringSettle.remove(id.raw);
    m_pendingDropCrossings.remove(id.raw);
    m_tileHolders.remove(id.raw);
    m_pendingEngineScreen.remove(id.raw);
    m_floatingViews.remove(id.raw);
    if (const auto refused = m_refusedFloats.constFind(id.raw); refused != m_refusedFloats.cend()) {
        // The choices are those of the group. The next first tab of it has them from now on.
        const RefusedFloat ofGroup = *refused;
        for (auto it = m_tileHolders.cbegin(); it != m_tileHolders.cend(); ++it) {
            if (it.value() == id.raw) {
                m_refusedFloats.insert(it.key(), ofGroup);
            }
        }
        m_refusedFloats.remove(id.raw);
    }
    m_floatsOfBefore.remove(id.raw);
    m_dialogFloats.remove(id.raw);
    m_skippedHiddenTiles.remove(id.raw);
    m_fullscreenViews.remove(id.raw);
    m_minimizedViews.remove(id.raw);
    m_maximizedViews.remove(id.raw);
    m_maximizedByStrip.remove(id.raw);
    if (const auto layer = m_preRuleLayers.constFind(id.raw);
        layer != m_preRuleLayers.cend() && m_compositor && m_compositor->views().alive(id)) {
        // The rules apply again at the next map. Without them, the window has the layer from before.
        const PreRuleLayerSnapshot before = *layer;
        const QScopedValueRollback<bool> guard(m_applyingRuleState, true);
        (void)m_compositor->setViewKeepAbove(id, before.keepAbove);
        (void)m_compositor->setViewKeepBelow(id, before.keepBelow);
    }
    clearWindowRuleState(id);
    if (m_activeResizeSession.has_value() && m_activeResizeView == id) {
        if (m_runtime && m_runtime->windowTracker()) {
            m_runtime->windowTracker()->cancelInteractiveResize(*m_activeResizeSession);
        }
        m_activeResizeSession.reset();
        m_activeResizeView = {};
        m_preResizeViews.clear();
        m_pendingInteractiveResizeFrames.clear();
        m_lastProposedResizeFrames.clear();
        m_inFlightResizeTxId = 0;
        m_lastResizeTxFrame = 0;
    }
    if (m_compositor && m_runtime) {
        if (const ViewCold* const vc = m_compositor->views().cold(id)) {
            const QString canonicalId = canonicalIdForView(*vc);
            if (m_decorationManager) {
                m_decorationManager->forgetWindow(canonicalId);
            }
            if (m_snapHandler) {
                m_snapHandler->onWindowClosed(canonicalId);
            }
            const QString screenId = engineScreenForView(id);
            if (m_tilingHandler) {
                m_tilingHandler->cleanupWindow(canonicalId);
                m_tilingHandler->desktopMoveStash().forget(canonicalId);
            }
            if (auto* ts = m_runtime->tilingService()) {
                ts->windowClosed(canonicalId);
            }
            if (auto* wt = m_runtime->windowTracker()) {
                wt->windowClosed(canonicalId, screenId);
                if (isFree) {
                    dropRecordOfFreeWindow(canonicalId);
                }
            }
        }
        if (!m_activeResizeSession.has_value()) {
            // The resize of this view can have held tiles back, and no engine sends them again.
            (void)applyAtomicLayout({}, /*resizing=*/false);
            if (m_unmappedWithMissedTile == id) {
                m_unmappedWithMissedTile = {};
                const QString screenId = screenIdForView(id);
                QSet<QString> laidOut;
                // A layout writes to the clients, and a client that is gone takes its windows with it.
                const std::vector<ViewId> views = m_compositor->views().ids();
                for (const ViewId other : views) {
                    // The engine lays out for a window that it shows now. Each part of a split screen has its own
                    // layout.
                    if (m_compositor->views().alive(other) && m_compositor->isViewVisibleOnActiveWorkspace(other)
                        && !m_compositor->isViewFullscreen(other) && m_compositor->hasTiledPlace(other)
                        && screenIdForView(other) == screenId && !laidOut.contains(engineScreenForView(other))) {
                        laidOut.insert(engineScreenForView(other));
                        layOutAgain(other);
                    }
                }
            }
        }
    }
    m_host.notifyWindowClosed(id);
    Q_EMIT viewClosed(id);
}

void PlacementController::handleViewDestroyed(ViewId id)
{
    handleViewUnmapped(id);
    m_pendingOutputMoves.remove(id.raw);
    m_placementOrderEpoch.remove(id.raw);
    m_userCrossedFromDuringSettle.remove(id.raw);
    m_pendingDropCrossings.remove(id.raw);
    if (m_screenChangeHandler) {
        m_screenChangeHandler->clearUserOutputMove(PhosphorHost::toWindowId(id));
    }
    m_unmappedOwnFrames.remove(id.raw);
    m_viewIdTexts.erase(id);
    m_reportedFrames.remove(id.raw);
    m_waitingRules.remove(id.raw);
    m_ruleScreens.remove(id.raw); // The engine can place a window that never maps.
}

void PlacementController::reportFrame(ViewId holder, const QString& stableId, const RectI& content, const RectI& frame)
{
    auto* const wt = m_runtime->windowTracker();
    if (!wt || frame.isEmpty()) {
        return;
    }
    RectI& reported = m_reportedFrames[holder.raw].content;
    const auto report = reported == content ? &PhosphorEngineRuntime::WindowTracker::restateFrameGeometry
                                            : &PhosphorEngineRuntime::WindowTracker::setFrameGeometry;
    reported = content;
    (wt->*report)(stableId, frame.x, frame.y, frame.width, frame.height);
}

void PlacementController::handleViewGeometryChanged(ViewId id, const RectI& geometry)
{
    bool screenChanged = false;
    bool isNewScreen = false; // Also the first screen of a window that mapped without one.
    QString prevScreen;
    QString currentScreen;
    if (m_compositor && m_runtime) {
        // The frame of a tab group is the frame of the tab that shows.
        const ViewId holder = tileHolderFor(id);
        const ViewCold* const vc = m_compositor->views().cold(holder);
        // The engine keeps the frame of a maximized or full screen window apart from its own frame. When a view
        // changes that state, its state report comes next and has the frame too. The engine must not get the frame
        // with the old state.
        const auto reported = m_reportedFrames.constFind(holder.raw);
        const bool isStateReported = !m_liveViews.contains(id.raw) || reported == m_reportedFrames.cend()
            || reported->fillsOutput == (m_compositor->isViewMaximized(id) || m_compositor->isViewFullscreen(id));
        if (vc && m_compositor->shownTabFor(id) == id && isStateReported) {
            reportFrame(holder, utf8ToQString(vc->stableId), geometry,
                        m_compositor->contentToFrameGeometry(id, geometry));
        }
        if (vc && m_compositor->shownTabFor(id) == id) {
            noteFreeFrame(id, /*isFromUser=*/false);
        }
        if (m_liveViews.contains(id.raw)) {
            currentScreen = screenIdForView(id);
            prevScreen = m_viewLastScreen.value(id.raw);
            if (!currentScreen.isEmpty() && currentScreen != prevScreen) {
                m_viewLastScreen.insert(id.raw, currentScreen);
                isNewScreen = true;
                screenChanged = !prevScreen.isEmpty();
            }
        }
    }
    PhosphorCompositor::WindowChangeFlags flags = PhosphorCompositor::WindowChangeFlags::Geometry;
    if (screenChanged) {
        flags |= PhosphorCompositor::WindowChangeFlags::Output;
    }
    m_host.notifyWindowChanged(id, flags);
    if (isNewScreen) {
        updateWaitingRules(id);
    }
    if (screenChanged) {
        const QString pendingEngine = takePendingEngineScreen(id, currentScreen);
        const ViewId holder = tileHolderFor(id);
        if (pendingEngine == currentScreen) {
            // Engine-initiated layout transaction already accounts for the destination screen.
        } else if (m_screenChangeHandler && m_screenChangeHandler->isScreenChangeInProgress()) {
            if (!hasActiveUserOutputOrder(holder) && !m_pendingOutputMoves.contains(holder.raw)) {
                m_screenChangeHandler->deferCrossing(PhosphorHost::toWindowId(id), prevScreen);
            }
        } else if (!m_dragTracker || m_dragTracker->draggedWindow() != PhosphorHost::toWindowId(id)) {
            handleWindowScreenCrossing(id, prevScreen, currentScreen);
        }
    }
    if (m_compositor && m_liveViews.contains(id.raw)
        && (screenChanged || m_ruleScreens.value(id.raw) != engineScreenForView(id))) {
        evaluateWindowRules(id, /*isInitialOpen=*/false);
    }
    Q_EMIT viewGeometryChanged(id);
}

void PlacementController::handleLayoutEndedByOrder(ViewId id)
{
    const QString pendingEngine = m_pendingEngineScreen.take(id.raw);
    const QString currentScreen = screenIdForView(id);
    if (!m_runtime || !m_liveViews.contains(id.raw) || pendingEngine.isEmpty() || currentScreen.isEmpty()
        || pendingEngine == currentScreen) {
        return;
    }
    // The engine has the window on the other screen already, so for the engine it comes back. This does not wait while
    // the outputs change: the window did not leave its screen, and a crossing that waits would look like one that did.
    if (!m_dragTracker || m_dragTracker->draggedWindow() != PhosphorHost::toWindowId(id)) {
        handleWindowScreenCrossing(id, pendingEngine, currentScreen);
    }
    evaluateWindowRules(id, /*isInitialOpen=*/false);
}

bool PlacementController::hasActiveUserOutputOrder(ViewId holder) const noexcept
{
    if (!holder.isValid()) {
        return false;
    }
    for (const ActiveUserOutputOrder& order : m_activeUserOutputOrders) {
        if (order.tracked && order.holder == holder) {
            return true;
        }
    }
    return false;
}

void PlacementController::handleViewOutputOrderAboutToRun(ViewId id, OutputId targetOutput, WorkspaceId targetWorkspace,
                                                          bool movesWholeGroup)
{
    if (!m_running || !m_compositor) {
        return;
    }
    if (m_suppressUserOrderTracking || m_openingView == id) {
        m_activeUserOutputOrders.push_back(ActiveUserOutputOrder{});
        return;
    }
    const ViewId shown = m_compositor->shownTabFor(id);
    // An order for a hidden tab alone does not move the group and must not replace or remove the group's order.
    if (!movesWholeGroup && shown != id) {
        m_activeUserOutputOrders.push_back(ActiveUserOutputOrder{});
        return;
    }
    const ViewId holder = tileHolderFor(id);
    if (!holder.isValid()) {
        m_activeUserOutputOrders.push_back(ActiveUserOutputOrder{});
        return;
    }
    const ViewHot* const shownVh = m_compositor->views().hot(shown);
    if (!shownVh) {
        m_activeUserOutputOrders.push_back(ActiveUserOutputOrder{});
        return;
    }
    if (!shownVh->mapped && m_openingPlaces.contains(shown.raw)) {
        giveBackPlace(m_openingPlaces.take(shown.raw));
    }
    const bool settling = m_screenChangeHandler && m_screenChangeHandler->isScreenChangeInProgress();
    const bool hasPending = m_pendingOutputMoves.contains(holder.raw);
    if (!settling) {
        m_userCrossedFromDuringSettle.remove(holder.raw);
        if (hasPending) {
            cancelPendingOutputMove(holder, /*markTouched=*/false, /*deferCrossingFromPreMove=*/false);
        } else {
            ++m_placementOrderEpoch[holder.raw];
        }
        m_activeUserOutputOrders.push_back(ActiveUserOutputOrder{});
        return;
    }
    const QString targetScreen = screenIdForOutput(targetOutput);
    const EnginePlace enginePlace = enginePlaceFor(holder);
    const bool engineMatchesTarget = !enginePlace.isHeld || enginePlace.screenId.isEmpty() || targetScreen.isEmpty()
        || PhosphorIdentity::VirtualScreenId::samePhysical(enginePlace.screenId, targetScreen);
    if (!hasPending && shownVh->mapped && shownVh->output == targetOutput
        && (!targetWorkspace.isValid() || shownVh->workspace == targetWorkspace) && engineMatchesTarget) {
        if (m_screenChangeHandler) {
            m_screenChangeHandler->noteUserTouched(PhosphorHost::toWindowId(holder));
            if (const ViewHot* const holderVh = m_compositor->views().hot(holder)) {
                if (const TabGroupCold* const group = m_compositor->tabGroups().cold(holderVh->tabGroup)) {
                    for (const ViewId tab : group->views) {
                        if (tab != holder) {
                            m_screenChangeHandler->noteUserTouched(PhosphorHost::toWindowId(tab));
                        }
                    }
                }
            }
            if (shown != holder) {
                m_screenChangeHandler->noteUserTouched(PhosphorHost::toWindowId(shown));
            }
        }
        ++m_placementOrderEpoch[holder.raw];
        m_activeUserOutputOrders.push_back(ActiveUserOutputOrder{});
        return;
    }
    m_userCrossedFromDuringSettle.remove(holder.raw);
    const std::optional<PendingOutputMove> prevPending =
        hasPending ? std::optional<PendingOutputMove>{m_pendingOutputMoves.value(holder.raw)} : std::nullopt;
    if (m_screenChangeHandler) {
        m_screenChangeHandler->noteUserOutputMove(PhosphorHost::toWindowId(holder));
        if (const ViewHot* const holderVh = m_compositor->views().hot(holder)) {
            if (const TabGroupCold* const group = m_compositor->tabGroups().cold(holderVh->tabGroup)) {
                for (const ViewId tab : group->views) {
                    m_screenChangeHandler->noteUserOutputMove(PhosphorHost::toWindowId(tab));
                }
            }
        }
        if (shown != holder) {
            m_screenChangeHandler->noteUserOutputMove(PhosphorHost::toWindowId(shown));
        }
    }
    PendingOutputMove& pending = m_pendingOutputMoves[holder.raw];
    if (!hasPending) {
        pending.preMoveOutput = shownVh->output;
        QString preScreen = screenIdForView(shown);
        if (preScreen.isEmpty()) {
            if (const auto offIt = m_screensThatAreOff.find(shownVh->output.raw); offIt != m_screensThatAreOff.end()) {
                preScreen = offIt->second;
            } else if (const OutputCold* const oc = m_compositor->outputs().cold(shownVh->output)) {
                preScreen = PhosphorScreens::ScreenIdentity::idForName(utf8ToQString(oc->name));
            }
        }
        pending.preMoveScreen = preScreen;
        pending.preMoveEngineScreen = enginePlace.screenId;
    }
    if (targetOutput != pending.preMoveOutput
        || (!targetScreen.isEmpty() && !pending.preMoveScreen.isEmpty()
            && !PhosphorIdentity::VirtualScreenId::samePhysical(targetScreen, pending.preMoveScreen))) {
        pending.crossedOtherOutput = true;
    }
    pending.targetOutput = targetOutput;
    if (const OutputCold* const targetCold = m_compositor->outputs().cold(targetOutput)) {
        pending.targetOutputName = utf8ToQString(targetCold->name);
    }
    pending.targetWorkspace = targetWorkspace;
    pending.movedTab = shown;
    pending.orderEpoch = ++m_placementOrderEpoch[holder.raw];
    pending.waitingForDragEnd = false;
    m_activeUserOutputOrders.push_back(ActiveUserOutputOrder{holder, prevPending, /*tracked=*/true});
}

void PlacementController::handleViewOutputOrderFinished(ViewId /*id*/, OutputId /*targetOutput*/,
                                                        WorkspaceId /*targetWorkspace*/, bool /*movesWholeGroup*/,
                                                        bool succeeded)
{
    if (m_activeUserOutputOrders.isEmpty()) {
        return;
    }
    const ActiveUserOutputOrder active = m_activeUserOutputOrders.takeLast();
    if (!active.tracked || !active.holder.isValid()) {
        return;
    }
    if (!succeeded) {
        if (active.previousPending.has_value()) {
            if (m_compositor && m_compositor->views().alive(active.holder)) {
                PendingOutputMove restored = *active.previousPending;
                restored.orderEpoch = m_placementOrderEpoch.value(active.holder.raw);
                m_pendingOutputMoves.insert(active.holder.raw, std::move(restored));
            }
        } else {
            cancelPendingOutputMove(active.holder, /*markTouched=*/false, /*deferCrossingFromPreMove=*/false);
        }
    }
}

void PlacementController::handleViewGeometryChosen(ViewId id)
{
    if (!m_running || !m_compositor || m_suppressUserOrderTracking || m_openingView == id) {
        return;
    }
    if (m_compositor->shownTabFor(id) != id) {
        return;
    }
    cancelPendingOutputMove(id, /*markTouched=*/true, /*deferCrossingFromPreMove=*/true);
}

void PlacementController::handleViewJoinedTabGroup(ViewId id)
{
    if (!m_running || !m_compositor || m_suppressUserOrderTracking) {
        return;
    }
    const ViewId holder = tileHolderFor(id);
    if (const ViewHot* const vh = m_compositor->views().hot(id); vh && vh->tabGroup.isValid()) {
        if (holder != id) {
            if (m_screenChangeHandler) {
                const PhosphorCompositor::WindowId wid = PhosphorHost::toWindowId(id);
                m_screenChangeHandler->clearUserOutputMove(wid);
                m_screenChangeHandler->noteUserTouched(wid);
                m_screenChangeHandler->clearDeferredCrossing(wid);
            }
            return;
        }
        if (const TabGroupCold* const group = m_compositor->tabGroups().cold(vh->tabGroup)) {
            ViewId survivor;
            for (const ViewId tab : group->views) {
                if (tab != id) {
                    if (const ViewHot* const tabVh = m_compositor->views().hot(tab); tabVh && tabVh->mapped) {
                        survivor = tab;
                        break;
                    }
                }
            }
            if (survivor.isValid()) {
                if (m_pendingOutputMoves.contains(id.raw)) {
                    transferPendingOutputMove(id, survivor);
                    if (const auto movedIt = m_pendingOutputMoves.find(survivor.raw);
                        movedIt != m_pendingOutputMoves.end()) {
                        movedIt->movedTab = survivor;
                    }
                }
                if (m_screenChangeHandler) {
                    const PhosphorCompositor::WindowId wid = PhosphorHost::toWindowId(id);
                    m_screenChangeHandler->clearUserOutputMove(wid);
                    m_screenChangeHandler->noteUserTouched(wid);
                    m_screenChangeHandler->clearDeferredCrossing(wid);
                }
                m_userCrossedFromDuringSettle.remove(id.raw);
                m_pendingDropCrossings.remove(id.raw);
                return;
            }
        }
    }
    cancelPendingOutputMove(id, /*markTouched=*/true, /*deferCrossingFromPreMove=*/false, /*clearDeferred=*/true);
}

void PlacementController::cancelPendingOutputMove(ViewId id, bool markTouched, bool deferCrossingFromPreMove,
                                                  bool clearDeferred)
{
    if (!m_compositor || !id.isValid()) {
        return;
    }
    const ViewId holder = tileHolderFor(id);
    if (!holder.isValid()) {
        return;
    }
    ++m_placementOrderEpoch[holder.raw];
    const auto it = m_pendingOutputMoves.find(holder.raw);
    const bool hadPending = (it != m_pendingOutputMoves.end());
    const PendingOutputMove old = hadPending ? it.value() : PendingOutputMove{};
    if (hadPending) {
        m_pendingOutputMoves.erase(it);
    }
    m_pendingDropCrossings.remove(holder.raw);
    if (!m_screenChangeHandler) {
        return;
    }
    const ViewId shown = m_compositor->shownTabFor(holder);
    const auto updateTab = [&](ViewId tab) {
        const PhosphorCompositor::WindowId wid = PhosphorHost::toWindowId(tab);
        m_screenChangeHandler->clearUserOutputMove(wid);
        if (markTouched) {
            m_screenChangeHandler->noteUserTouched(wid);
        }
        if (clearDeferred) {
            m_screenChangeHandler->clearDeferredCrossing(wid);
        }
    };
    updateTab(holder);
    if (const ViewHot* const holderVh = m_compositor->views().hot(holder)) {
        if (const TabGroupCold* const group = m_compositor->tabGroups().cold(holderVh->tabGroup)) {
            for (const ViewId tab : group->views) {
                if (tab != holder) {
                    updateTab(tab);
                }
            }
        }
    }
    if (shown != holder) {
        updateTab(shown);
    }
    if (clearDeferred) {
        m_userCrossedFromDuringSettle.remove(holder.raw);
    }
    if (deferCrossingFromPreMove && hadPending && !old.preMoveScreen.isEmpty()) {
        if (m_screenChangeHandler->isScreenChangeInProgress()) {
            m_screenChangeHandler->deferCrossing(PhosphorHost::toWindowId(shown), old.preMoveScreen);
            m_userCrossedFromDuringSettle.insert(holder.raw, old.preMoveScreen);
        } else {
            const PhosphorCompositor::WindowId dragged =
                m_dragTracker ? m_dragTracker->draggedWindow() : PhosphorCompositor::WindowId{};
            if (dragged.isValid()
                && (dragged == PhosphorHost::toWindowId(shown) || dragged == PhosphorHost::toWindowId(id))) {
                m_pendingDropCrossings.insert(holder.raw, old.preMoveScreen);
            } else {
                const QString currentScreen = screenIdForView(shown);
                if (!currentScreen.isEmpty() && currentScreen != old.preMoveScreen
                    && !PhosphorIdentity::VirtualScreenId::samePhysical(old.preMoveScreen, currentScreen)) {
                    handleWindowScreenCrossing(shown, old.preMoveScreen, currentScreen);
                    evaluateWindowRules(shown, /*isInitialOpen=*/false);
                }
            }
        }
    } else if (deferCrossingFromPreMove && !hadPending && m_screenChangeHandler->isScreenChangeInProgress()) {
        const EnginePlace place = enginePlaceFor(holder);
        if (place.isHeld && !place.screenId.isEmpty()) {
            m_userCrossedFromDuringSettle.insert(holder.raw, place.screenId);
        }
    }
}

void PlacementController::transferPendingOutputMove(ViewId fromHolder, ViewId toHolder)
{
    if (!fromHolder.isValid() || !toHolder.isValid() || fromHolder == toHolder) {
        return;
    }
    if (const auto it = m_pendingOutputMoves.find(fromHolder.raw); it != m_pendingOutputMoves.end()) {
        PendingOutputMove moved = it.value();
        m_pendingOutputMoves.erase(it);
        const std::uint64_t nextEpoch =
            std::max(m_placementOrderEpoch.value(fromHolder.raw), m_placementOrderEpoch.value(toHolder.raw)) + 1;
        m_placementOrderEpoch.insert(toHolder.raw, nextEpoch);
        m_placementOrderEpoch.remove(fromHolder.raw);
        moved.orderEpoch = nextEpoch;
        m_pendingOutputMoves.insert(toHolder.raw, std::move(moved));
    }
}

void PlacementController::executePendingOutputMoves()
{
    if (!m_running || !m_compositor || m_pendingOutputMoves.isEmpty()) {
        return;
    }
    // Keep pending orders while no output is enabled (for example when all outputs go away for a moment).
    if (m_host.outputs().isEmpty()) {
        return;
    }
    const QList<std::uint64_t> keys = m_pendingOutputMoves.keys();
    const QPointer<PlacementController> self(this);
    for (const std::uint64_t holderRaw : keys) {
        if (!self || !m_running || !m_compositor) {
            return;
        }
        const auto it = m_pendingOutputMoves.find(holderRaw);
        if (it == m_pendingOutputMoves.end()) {
            continue;
        }
        const ViewId holder{holderRaw};
        const ViewId shown = m_compositor->shownTabFor(holder);
        const ViewHot* const shownVh = m_compositor->views().hot(shown);
        const bool dragging = (shownVh && shownVh->interactiveMoving)
            || (m_dragTracker && m_dragTracker->draggedWindow() == PhosphorHost::toWindowId(shown));
        if (dragging) {
            it->waitingForDragEnd = true;
            continue;
        }
        const PendingOutputMove pending = it.value();
        m_pendingOutputMoves.erase(it);
        executePendingOutputMove(holder, pending);
    }
}

void PlacementController::executePendingOutputMove(ViewId holder, const PendingOutputMove& pending)
{
    if (!m_running || !m_compositor || !holder.isValid() || !m_compositor->views().alive(holder)) {
        return;
    }
    if (m_placementOrderEpoch.value(holder.raw) != pending.orderEpoch) {
        return;
    }
    const ViewId shown = m_compositor->shownTabFor(holder);
    const ViewHot* vh = m_compositor->views().hot(shown);
    if (!vh || !vh->mapped) {
        return;
    }

    OutputId resolvedTarget;
    if (pending.targetOutput.isValid() && m_compositor->outputs().alive(pending.targetOutput)) {
        resolvedTarget = pending.targetOutput;
    } else if (!pending.targetOutputName.isEmpty()) {
        const QByteArray nameUtf8 = pending.targetOutputName.toUtf8();
        resolvedTarget = m_compositor->outputByName(
            std::string_view(nameUtf8.constData(), static_cast<std::size_t>(nameUtf8.size())));
    }

    const OutputHot* const targetOh = resolvedTarget.isValid() ? m_compositor->outputs().hot(resolvedTarget) : nullptr;
    if (targetOh && !targetOh->enabled) {
        if (vh->output != resolvedTarget) {
            const QScopedValueRollback<bool> suppress(m_suppressUserOrderTracking, true);
            (void)m_compositor->moveViewToOutput(shown, resolvedTarget);
        }
        const QString canonicalId = canonicalIdForView(holder);
        if (!canonicalId.isEmpty() && m_runtime && m_runtime->windowTracker()) {
            for (PhosphorEngine::PlacementEngineBase* const engine :
                 std::array<PhosphorEngine::PlacementEngineBase*, 3>{
                     m_runtime->windowTracker()->snapEngine(),
                     qobject_cast<PhosphorEngine::PlacementEngineBase*>(m_runtime->autotileEngine()),
                     qobject_cast<PhosphorEngine::PlacementEngineBase*>(m_runtime->scrollEngine()),
                 }) {
                if (engine) {
                    engine->releaseWindowOffScreen(canonicalId, QString());
                }
            }
        }
        if (m_tilingHandler && !canonicalId.isEmpty()) {
            m_tilingHandler->clearWindowTiledAllScreens(canonicalId);
            syncTiledStates();
        }
        queueZoneFrames();
        m_pendingOutputMoves.insert(holder.raw, pending);
        return;
    }

    const QScopedValueRollback<bool> suppress(m_suppressUserOrderTracking, true);
    if (targetOh && targetOh->enabled) {
        const QString targetScreen = screenIdForOutput(resolvedTarget);
        if (targetScreen.isEmpty()) {
            return;
        }
        const EnginePlace place = enginePlaceFor(shown);
        const QString fromScreen = (place.isHeld && !place.screenId.isEmpty()) ? place.screenId : pending.preMoveScreen;
        const auto collectPendingMembers = [&]() {
            QList<std::uint64_t> members;
            members.append(shown.raw);
            if (holder != shown) {
                members.append(holder.raw);
            }
            if (vh && vh->tabGroup.isValid()) {
                if (const TabGroupCold* const group = m_compositor->tabGroups().cold(vh->tabGroup)) {
                    for (const ViewId tab : group->views) {
                        if (tab.isValid() && !members.contains(tab.raw)) {
                            members.append(tab.raw);
                        }
                    }
                }
            }
            return members;
        };
        const bool needsWorkspace = pending.targetWorkspace.isValid()
            && m_compositor->workspaces().alive(pending.targetWorkspace) && vh->workspace != pending.targetWorkspace;
        if (needsWorkspace) {
            const QList<std::uint64_t> members = collectPendingMembers();
            for (const std::uint64_t raw : members) {
                m_pendingEngineScreen.insert(raw, targetScreen);
            }
            (void)m_compositor->moveViewToWorkspace(shown, pending.targetWorkspace);
            for (const std::uint64_t raw : members) {
                m_pendingEngineScreen.remove(raw);
            }
            vh = m_compositor->views().hot(shown);
            if (!vh || !vh->mapped) {
                return;
            }
        }
        const LayoutTransactionEntry* const waitingTx = m_compositor->layoutTransactions().entryFor(shown);
        const OutputId txOutput = waitingTx
            ? (waitingTx->output.isValid() ? waitingTx->output
                                           : m_compositor->outputForFrame(waitingTx->targetGeometry))
            : OutputId{};
        const bool waitingForOtherOutput = waitingTx && txOutput != resolvedTarget;
        if (vh->output != resolvedTarget || waitingForOtherOutput) {
            const QList<std::uint64_t> members = collectPendingMembers();
            for (const std::uint64_t raw : members) {
                m_pendingEngineScreen.insert(raw, targetScreen);
            }
            (void)m_compositor->moveViewToOutput(shown, resolvedTarget);
            for (const std::uint64_t raw : members) {
                m_pendingEngineScreen.remove(raw);
            }
            vh = m_compositor->views().hot(shown);
            if (!vh || !vh->mapped) {
                return;
            }
        }
        if (!fromScreen.isEmpty() && fromScreen != targetScreen
            && !PhosphorIdentity::VirtualScreenId::samePhysical(fromScreen, targetScreen)) {
            handleWindowScreenCrossing(shown, fromScreen, targetScreen);
            evaluateWindowRules(shown, /*isInitialOpen=*/false);
        } else if (place.isHeld) {
            if (place.isTiling()) {
                layOutAgain(shown);
            } else if (pending.crossedOtherOutput && m_runtime && m_runtime->windowTracker()) {
                if (auto* const snap = m_runtime->windowTracker()->snapEngine()) {
                    snap->uncommitSnap(canonicalIdForView(holder));
                }
                updateZoneFrame(holder, RectI{});
                queueZoneFrames();
                evaluateWindowRules(shown, /*isInitialOpen=*/false);
            }
        } else {
            if (!vh->floating || vh->floatsWithoutChoice) {
                announceOpenWindows({engineScreenForView(shown)}, {holder.raw});
            }
            evaluateWindowRules(shown, /*isInitialOpen=*/false);
        }
        return;
    }

    // Target output was removed for good: sync the engine to the view's current live output so no stale place remains.
    const QString currentScreen = screenIdForView(shown);
    if (currentScreen.isEmpty()) {
        return;
    }
    const EnginePlace place = enginePlaceFor(shown);
    const QString fromScreen = (place.isHeld && !place.screenId.isEmpty()) ? place.screenId : pending.preMoveScreen;
    if (!fromScreen.isEmpty() && fromScreen != currentScreen
        && !PhosphorIdentity::VirtualScreenId::samePhysical(fromScreen, currentScreen)) {
        handleWindowScreenCrossing(shown, fromScreen, currentScreen);
        evaluateWindowRules(shown, /*isInitialOpen=*/false);
    } else if (place.isHeld) {
        if (place.isTiling()) {
            layOutAgain(shown);
        } else if (pending.crossedOtherOutput && m_runtime && m_runtime->windowTracker()) {
            if (auto* const snap = m_runtime->windowTracker()->snapEngine()) {
                snap->uncommitSnap(canonicalIdForView(holder));
            }
            updateZoneFrame(holder, RectI{});
            queueZoneFrames();
            evaluateWindowRules(shown, /*isInitialOpen=*/false);
        }
    } else {
        if (!vh->floating || vh->floatsWithoutChoice) {
            announceOpenWindows({engineScreenForView(shown)}, {holder.raw});
        }
        evaluateWindowRules(shown, /*isInitialOpen=*/false);
    }
}

void PlacementController::handleViewFocusChanged(ViewId id)
{
    if (m_compositor && m_runtime && id.isValid()) {
        if (const ViewCold* const vc = m_compositor->views().cold(id)) {
            // The engine shortcuts act on the window that is active here, and the engine knows a tab group by the
            // tab that holds its tile. From a modal dialog, the steps to another tile start at the window that it
            // blocks.
            const ViewId tiled = tiledWindowFor(id);
            const ViewId holderId = tileHolderFor(tiled);
            const ViewCold* const holder = m_compositor->views().cold(holderId);
            const QString stableId = utf8ToQString(holder ? holder->stableId : vc->stableId);
            QString screenId = engineScreenForView(tiled);
            if (m_screenChangeHandler && m_screenChangeHandler->isScreenChangeInProgress()) {
                if (const auto pendingIt = m_pendingOutputMoves.constFind(holderId.raw);
                    pendingIt != m_pendingOutputMoves.cend()) {
                    const EnginePlace place = enginePlaceFor(holderId);
                    if (place.isHeld && !place.screenId.isEmpty()) {
                        screenId = place.screenId;
                    } else if (!pendingIt->preMoveScreen.isEmpty()) {
                        screenId = pendingIt->preMoveScreen;
                    }
                }
            }
            if (auto* wt = m_runtime->windowTracker()) {
                wt->windowActivated(stableId, screenId);
            }
            if (auto* ts = m_runtime->tilingService()) {
                ts->notifyWindowFocused(engineWindowIdForView(tiled), screenId);
            }
        }
    }
    const ViewId prevFocused = m_lastFocusedView;
    m_lastFocusedView = id;
    if (prevFocused.isValid() && prevFocused != id && m_liveViews.contains(prevFocused.raw)) {
        evaluateWindowRules(prevFocused, /*isInitialOpen=*/false);
    }
    if (id.isValid() && m_liveViews.contains(id.raw)) {
        evaluateWindowRules(id, /*isInitialOpen=*/false);
    }
    if (id.isValid()) {
        m_host.notifyWindowChanged(id, PhosphorCompositor::WindowChangeFlags::Active);
    }
    Q_EMIT viewFocused(id);
}

void PlacementController::handleViewMetadataChanged(ViewId id)
{
    // Skip pre-map metadata updates (for example set_title before set_app_id)
    // so WindowRegistry does not freeze an empty-class "|<stableId>" key before
    // handleViewMapped publishes the initial window metadata.
    if (m_liveViews.contains(id.raw)) {
        publishViewMetadata(id);
        evaluateWindowRules(id, /*isInitialOpen=*/false);
        const ViewCold* const vc = m_compositor ? m_compositor->views().cold(id) : nullptr;
        const QString screenId = engineScreenForView(id);
        if (vc && !vc->appId.empty() && m_waitingRules.contains(id.raw) && m_compositor->isViewMaximized(id)
            && !m_compositor->isViewFullscreen(id) && m_tilingHandler && m_tilingHandler->isScrollingScreen(screenId)) {
            // The window opened maximized without an app ID. Its rule can count now, with its first tile.
            announceOpenWindows({screenId}, {id.raw});
        }
    }
    m_host.notifyWindowChanged(id, PhosphorCompositor::WindowChangeFlags::Caption);
    Q_EMIT viewMetadataChanged(id);
}

void PlacementController::handleViewStateChanged(ViewId id)
{
    queueZoneFrames();
    if (const auto own = m_preRuleLayers.find(id.raw);
        own != m_preRuleLayers.end() && !m_applyingRuleState && m_compositor) {
        const ViewHot* const vh = m_compositor->views().hot(id);
        if (vh && (vh->keepAbove != own->ruleAbove || vh->keepBelow != own->ruleBelow)) {
            // The user or the client chose another layer. The rule applies again, and this layer comes after it.
            own->keepAbove = vh->keepAbove;
            own->keepBelow = vh->keepBelow;
            // It also ends the layer that a command chose before.
            if (const auto chosen = m_windowProperties.find(id.raw); chosen != m_windowProperties.end()) {
                chosen->keepAbove.reset();
                chosen->keepBelow.reset();
            }
        }
    }
    // The window can have lost the tag that shows it.
    queueSkippedHiddenLayouts();
    if (m_liveViews.contains(id.raw)) {
        const ViewHot* const hot = m_compositor ? m_compositor->views().hot(id) : nullptr;
        updateWaitingRules(id);
        const bool minimizedChanged = hot && hot->minimized != m_minimizedViews.contains(id.raw);
        if (minimizedChanged || (hot && hot->floating != m_floatingViews.contains(id.raw))) {
            queueHiddenLayoutsOf(id);
        }
        const bool isNewChoice = hot && hot->floating != m_floatingViews.contains(id.raw);
        if (minimizedChanged) {
            endFloatOfBefore(id);
            reportFloat(id);
        }
        publishViewMetadata(id);
        if (m_refusedFloats.contains(id.raw) && !isNewChoice) {
            // The window can have moved to a workspace that shows.
            reportRefusedFloat(id);
        }
        if (const auto holder = m_tileHolders.constFind(id.raw); holder != m_tileHolders.cend()) {
            publishViewMetadata(ViewId{holder.value()});
        }
        if (minimizedChanged) {
            reportFloat(id);
        }
    }
    if (m_compositor && m_runtime && m_liveViews.contains(id.raw)) {
        if (!m_applyingEngineFloat) {
            if (const ViewHot* const vh = m_compositor->views().hot(id)) {
                const bool nowFloating = vh->floating;
                const bool wasFloating = m_floatingViews.contains(id.raw);
                if (nowFloating != wasFloating) {
                    // The float of a dialog is no choice of the user, and neither is its end.
                    bool isOfDialog = m_dialogFloats.remove(id.raw);
                    if (nowFloating) {
                        m_floatingViews.insert(id.raw);
                        if (m_compositor->isEffectiveDialog(vh->toplevel)) {
                            m_dialogFloats.insert(id.raw);
                            isOfDialog = true;
                        }
                    } else {
                        m_floatingViews.remove(id.raw);
                    }
                    // Only the tab that holds the tile of its group reports for the group.
                    const QString canonicalId = m_tileHolders.contains(id.raw) ? QString() : canonicalIdForView(id);
                    if (nowFloating && m_tilingHandler && !canonicalId.isEmpty()) {
                        m_tilingHandler->clearWindowTiledAllScreens(canonicalId);
                        syncTiledStates();
                    }
                    const QPointer<PlacementController> self(this);
                    const ViewId floatHolder = tileHolderFor(id);
                    const bool hasPendingOutputMove = m_pendingOutputMoves.contains(floatHolder.raw);
                    // On a workspace that does not show, the engine keeps the zone of a float.
                    bool hasKeptZone = false;
                    if (auto* wt = m_runtime->windowTracker()) {
                        if (!canonicalId.isEmpty()) {
                            hasKeptZone = !nowFloating && !wt->getZoneForWindow(canonicalId).isEmpty();
                            const QScopedValueRollback<ViewId> floatToggleGuard(
                                m_floatTogglePendingMoveHolder,
                                hasPendingOutputMove ? floatHolder : m_floatTogglePendingMoveHolder);
                            // A tab takes the float of its group. The engine hears only of a float that the user made.
                            if (!nowFloating || !vh->floatsWithoutChoice || enginePlaceFor(id).isHeld) {
                                reportChoice(id, nowFloating, /*isForAll=*/!isOfDialog);
                            } else {
                                dropRefusedFloatInView(id);
                            }
                        }
                    }
                    if (!self || !m_running || !m_compositor) {
                        return;
                    }
                    if (nowFloating && m_compositor->shownTabFor(id) == id) {
                        giveFloatItsFrame(id);
                    }
                    if (hasKeptZone && !hasPendingOutputMove) {
                        giveKeptZoneItsFrame(id);
                    }
                    if (!nowFloating && m_tilingHandler && !canonicalId.isEmpty() && !enginePlaceFor(id).isHeld) {
                        const ViewHot* const liveVh = m_compositor->views().hot(id);
                        if (liveVh && liveVh->mapped && !liveVh->minimized && !liveVh->floating
                            && !m_compositor->isViewFullscreen(id)
                            && !m_compositor->isEffectiveDialog(liveVh->toplevel)) {
                            const QString screenId = engineScreenForView(id);
                            if (isManagedScreen(screenId)) {
                                const QSize minSz = minSizeForEngines(id);
                                (void)m_tilingHandler->notifyWindowOpened(canonicalId, screenId, minSz,
                                                                          /*focusEligible=*/false);
                                syncTiledStates();
                            }
                        }
                    }
                }
            }
        }
        const bool isFs = m_compositor->isViewFullscreen(id);
        const bool wasFs = m_fullscreenViews.contains(id.raw);
        if (isFs != wasFs && !m_applyingRuleState) {
            if (isFs) {
                m_fullscreenViews.insert(id.raw);
            } else {
                m_fullscreenViews.remove(id.raw);
            }
            // A hidden tab can leave fullscreen too. The tile of its group is held while the tab that shows is
            // fullscreen.
            const ViewId shown = m_compositor->shownTabFor(id);
            if (isFs ? shown == id : !m_compositor->isViewFullscreen(shown)) {
                setEngineFullscreenHold(id, isFs);
            }
            if (!isFs) {
                endFloatOfBefore(id);
                // The tiling engine takes no fullscreen window, so a window that opened or got the tile of its group
                // in that state has no place yet.
                restorePlaces({engineScreenForView(id)});
            }
        }
        const ViewHot* const vh = m_compositor->views().hot(id);
        const bool minimized = vh && vh->minimized;
        if (minimized != m_minimizedViews.contains(id.raw)) {
            if (minimized) {
                m_minimizedViews.insert(id.raw);
            } else {
                m_minimizedViews.remove(id.raw);
                takeFloatLeftByMinimize(id);
                // The mode can have changed while the window was minimized, and then no engine has a place for it.
                restorePlaces({engineScreenForView(id)});
            }
        }
        const bool maximized = m_compositor->isViewMaximized(id);
        if (maximized != m_maximizedViews.contains(id.raw)) {
            if (maximized) {
                m_maximizedViews.insert(id.raw);
            } else {
                m_maximizedViews.remove(id.raw);
            }
            // First, because another layout of the strip would bring the old state back.
            if (!m_applyingStripMaximize && !giveMaximizeToStrip(id) && !maximized && m_compositor) {
                // A strip can keep the state for a window that it does not lay out now. It hears later that it ended.
                const std::uint64_t holder = tileHolderFor(id).raw;
                if (m_compositor->shownTabFor(id) == id || m_maximizedByStrip.value(holder).view == id) {
                    m_maximizedByStrip.insert(holder, StripMaximize{});
                }
            }
            if (!maximized && !m_applyingStripMaximize) {
                // The layout can have changed while the window kept the maximized area.
                restorePlaces({engineScreenForView(id)});
            }
        }
        if (!m_applyingRuleState && m_liveViews.contains(id.raw)) {
            evaluateWindowRules(id, /*isInitialOpen=*/false);
        }
    }
    m_host.notifyWindowChanged(
        id,
        PhosphorCompositor::WindowChangeFlags::Maximized | PhosphorCompositor::WindowChangeFlags::Fullscreen
            | PhosphorCompositor::WindowChangeFlags::Minimized | PhosphorCompositor::WindowChangeFlags::Desktop);
    // A no-border change is a state change, and it changes the tile insets, so the minimum the
    // engines lay out. Last: an engine can relayout or float the view at once, and its nested
    // changes must not run before the writes above.
    reportMinSizeIfChanged(id);
    giveMinimizedFloatItsFrame(id);
    Q_EMIT viewStateChanged(id);
}

bool PlacementController::handleViewMoveResizeStarted(ViewId id, bool isResize, std::uint32_t edges,
                                                      const RectI& /*startGeometry*/)
{
    const auto hostEdges = PhosphorHost::toMoveResizeEdge(edges);
    if (m_dragTracker) {
        m_dragTracker->setPointerButtonsHeld(m_compositor && !m_compositor->input().pressedButtons().empty());
    }
    // The window gets the focus while its move begins. A layout for the new focus left it out already.
    const bool missedAtBegin = std::exchange(m_gestureMissedTile, false);
    m_unmappedWithMissedTile = {};
    if (!isResize) {
        const PhosphorProtocol::WindowGeometryList zone = zoneGeometryFor(id);
        const ViewHot* const vh = m_compositor ? m_compositor->views().hot(id) : nullptr;
        m_moveStart = {.holder = tileHolderFor(id),
                       .zone = zone.isEmpty() ? QRect{} : zone.constFirst().toRect(),
                       .screenId = screenIdForView(id),
                       .workArea = workAreaForView(id),
                       .output = vh ? vh->output : OutputId{},
                       .ownFrame = vh && vh->hasZoneFrame ? ownFrameOf(id) : RectI{},
                       .engineScreenId = engineScreenForView(id)};
    }
    m_host.notifyWindowMoveResizeStarted(id, isResize, hostEdges);
    m_moveStart.missedTile = missedAtBegin;

    if (!isResize || !m_compositor || !m_runtime || !m_runtime->windowTracker()) {
        return false;
    }

    const ViewCold* const vc = m_compositor->views().cold(id);
    if (!vc) {
        return false;
    }
    const QString stableId = utf8ToQString(vc->stableId);
    const QString canonicalId = engineWindowIdForView(id);
    const QString screenId = engineScreenForView(id);
    const PhosphorEngine::ResizeEdges resizeEdges = toResizeEdges(edges);
    if (resizeEdges == PhosphorEngine::ResizeEdges{}) {
        return false;
    }

    auto session = m_runtime->windowTracker()->beginInteractiveResize(canonicalId, resizeEdges, screenId);
    if (!session.has_value() && canonicalId != stableId) {
        session = m_runtime->windowTracker()->beginInteractiveResize(stableId, resizeEdges, screenId);
    }
    if (!session.has_value()) {
        return false;
    }

    m_activeResizeSession = session;
    m_activeResizeView = id;
    m_pendingInteractiveResizeFrames.clear();
    m_lastProposedResizeFrames.clear();
    m_preResizeViews.clear();
    m_inFlightResizeTxId = 0;
    m_lastResizeTxFrame = 0;
    const ViewHot* const resizedVh = m_compositor->views().hot(id);
    const OutputId resizedOutput = resizedVh ? resizedVh->output : OutputId{};
    m_activeResizeOutput = resizedOutput;
    for (const ViewId vid : m_compositor->views().ids()) {
        const ViewHot* const vh = m_compositor->views().hot(vid);
        if (vh && m_compositor->isViewVisibleOnActiveWorkspace(vid) && vh->output == resizedOutput
            && !vh->geometry.isEmpty()) {
            const bool inState = m_compositor->isViewMaximized(vid) || m_compositor->isViewFullscreen(vid);
            const RectI placeFrame = m_compositor->ownFrame(vid);
            const bool isTab = vh->tabGroup.isValid() && !inState && !placeFrame.isEmpty();
            m_preResizeViews.push_back(PreResizeView{
                .view = vid,
                .frame = isTab ? placeFrame : m_compositor->viewFrameGeometry(vid),
                .placeFrame = placeFrame,
                .inState = inState,
            });
        }
    }
    return true;
}

void PlacementController::handleViewMoveResizeUpdated(ViewId id, bool isResize, std::uint32_t /*edges*/,
                                                      double pointerX, double pointerY, std::int32_t dxTotal,
                                                      std::int32_t dyTotal)
{
    if (!isResize) {
        if (const ViewHot* const vh = m_compositor ? m_compositor->views().hot(id) : nullptr;
            vh && vh->output != m_moveStart.output) {
            // The layout of the other output can have taken the window.
            m_moveStart.missedTile = true;
        }
        if (m_dragTracker) {
            m_dragTracker->updateCursorPosition(QPointF(pointerX, pointerY));
        }
        return;
    }

    if (!m_activeResizeSession.has_value() || m_activeResizeView != id || !m_runtime || !m_runtime->windowTracker()) {
        return;
    }

    const PhosphorEngine::LayoutProposal proposal =
        m_runtime->windowTracker()->updateInteractiveResize(*m_activeResizeSession, QPoint(dxTotal, dyTotal));
    if (!proposal.valid || proposal.frames.isEmpty()) {
        return;
    }

    bool changed = (proposal.frames.size() != m_lastProposedResizeFrames.size());
    if (!changed) {
        for (const auto& entry : proposal.frames) {
            const auto it = m_lastProposedResizeFrames.constFind(entry.windowId);
            if (it == m_lastProposedResizeFrames.cend() || it.value() != entry.geometry) {
                changed = true;
                break;
            }
        }
    }
    if (!changed) {
        return;
    }

    m_lastProposedResizeFrames.clear();
    for (const auto& entry : proposal.frames) {
        m_lastProposedResizeFrames.insert(entry.windowId, entry.geometry);
    }

    if (!canDispatchInteractiveResizeTx(/*allowSupersedeOtherTx=*/true)) {
        m_pendingInteractiveResizeFrames = proposal.frames;
        return;
    }

    dispatchInteractiveResizeFrames(proposal.frames);
}

bool PlacementController::canDispatchInteractiveResizeTx(bool allowSupersedeOtherTx) const noexcept
{
    if (!m_compositor) {
        return false;
    }
    if (m_compositor->layoutTransactions().isActive(m_inFlightResizeTxId)) {
        return false;
    }
    // A layout of another output does not hold the resize.
    const LayoutTransactionManager& layouts = m_compositor->layoutTransactions();
    if (!allowSupersedeOtherTx
        && (layouts.entryFor(m_activeResizeView) || layouts.hasTransactionOn(m_activeResizeOutput))) {
        return false;
    }
    const std::uint64_t curFrame = m_compositor->presentedFrameSequence();
    if (curFrame > 0 && m_lastResizeTxFrame == curFrame) {
        return false;
    }
    return true;
}

void PlacementController::dispatchInteractiveResizeFrames(const QVector<PhosphorEngine::WindowFrameProposal>& frames)
{
    if (!m_compositor || frames.isEmpty()) {
        return;
    }
    m_pendingInteractiveResizeFrames.clear();
    m_inFlightResizeTxId = 0;
    const std::uint64_t txId = applyAtomicLayout(frames, /*resizing=*/true, m_activeResizeOutput);
    if (txId != 0) {
        ++m_interactiveResizeTxCount;
        if (m_compositor && m_activeResizeSession.has_value()) {
            m_lastResizeTxFrame = m_compositor->presentedFrameSequence();
            if (m_compositor->layoutTransactions().isActive(txId)) {
                m_inFlightResizeTxId = txId;
            }
        }
    }
}

void PlacementController::handleLayoutTransactionCompleted(std::uint64_t txId, bool /*timedOut*/)
{
    if (m_inFlightResizeTxId == txId) {
        m_inFlightResizeTxId = 0;
    }
    if (!m_activeResizeSession.has_value() || m_pendingInteractiveResizeFrames.isEmpty()
        || !canDispatchInteractiveResizeTx(/*allowSupersedeOtherTx=*/false)) {
        return;
    }
    const auto pending = std::move(m_pendingInteractiveResizeFrames);
    m_pendingInteractiveResizeFrames.clear();
    dispatchInteractiveResizeFrames(pending);
}

void PlacementController::handleFrameFinished(std::uint64_t /*frameSequence*/)
{
    if (!m_activeResizeSession.has_value() || m_pendingInteractiveResizeFrames.isEmpty()
        || !canDispatchInteractiveResizeTx(/*allowSupersedeOtherTx=*/false)) {
        return;
    }
    const auto pending = std::move(m_pendingInteractiveResizeFrames);
    m_pendingInteractiveResizeFrames.clear();
    dispatchInteractiveResizeFrames(pending);
}

void PlacementController::restoreLayoutBeforeResize(const QVector<PreResizeView>& views,
                                                    const QHash<QString, QRect>& finalFrames, OutputId output)
{
    if (!m_compositor) {
        return;
    }
    QSet<std::uint64_t> affectedViews;
    for (auto it = finalFrames.cbegin(); it != finalFrames.cend(); ++it) {
        if (const ViewId vid = resolveViewByWindowId(it.key()); vid.isValid()) {
            affectedViews.insert(m_compositor->shownTabFor(vid).raw);
        }
    }
    const auto isAffected = [&](const PreResizeView& pre) {
        return m_compositor->views().alive(pre.view) && affectedViews.contains(m_compositor->shownTabFor(pre.view).raw);
    };
    const bool all = std::none_of(views.cbegin(), views.cend(), isAffected);
    std::vector<LayoutTransactionTarget> targets;
    for (const PreResizeView& pre : views) {
        if (!m_compositor->views().alive(pre.view) || (!all && !isAffected(pre))) {
            continue;
        }
        // The frame of a view in a state is the area of that state. It has no use after the state ended.
        const ViewId shown = m_compositor->shownTabFor(pre.view);
        const bool stateEnded =
            pre.inState && !m_compositor->isViewMaximized(shown) && !m_compositor->isViewFullscreen(shown);
        const RectI frame = stateEnded ? pre.placeFrame : pre.frame;
        if (frame.isEmpty()) {
            continue;
        }
        LayoutTransactionTarget target = resizeTarget(pre.view, frame, output, /*resizing=*/false);
        target.placeFrame = pre.placeFrame;
        targets.push_back(target);
    }
    takeSkippedTiles(targets);
    if (!targets.empty()) {
        recordEngineMoveTargets(targets);
        (void)m_compositor->beginLayoutTransaction(targets);
    }
}

void PlacementController::noteLayoutChange(const QString& screenId)
{
    if (screenId.isEmpty() || screenId == m_moveStart.screenId
        || PhosphorIdentity::VirtualScreenId::samePhysical(screenId, m_moveStart.screenId)) {
        m_moveStart.missedTile = true;
    }
    if (m_compositor) {
        m_compositor->noteStripChange(outputIdForScreenId(screenId));
    }
}

RectI PlacementController::workAreaForView(ViewId id) const
{
    const ViewHot* const vh = m_compositor ? m_compositor->views().hot(id) : nullptr;
    const OutputHot* const output = vh ? m_compositor->outputs().hot(vh->output) : nullptr;
    return output ? output->workArea() : RectI{};
}

void PlacementController::takePlaceAfterCancel(ViewId id, const MoveStart& start)
{
    if (!m_compositor->views().alive(id)) {
        return;
    }
    const ViewHot* const shown = m_compositor->views().hot(m_compositor->shownTabFor(id));
    const bool isHeldAgain = shown && shown->interactiveMoving;
    if (isViewManagedByPlacement(id)) {
        if (isHeldAgain) {
            // The engine leaves the window out again. The end of this move lays it out.
            m_moveStart.missedTile =
                m_moveStart.missedTile || start.missedTile || workAreaForView(id) != start.workArea;
            return;
        }
        // The window has its old place again. While the layout is the same, a client that rounds its size would get
        // that size again.
        if (start.missedTile || workAreaForView(id) != start.workArea) {
            layOutAgain(id);
        }
        return;
    }
    // The user can have made the window smaller in its zone, and a click on the title bar is a cancelled move. So only
    // a zone that changed during the move applies. A window that the user dropped on another one has the place of that
    // group.
    if (tileHolderFor(id) != start.holder) {
        return;
    }
    if (isHeldAgain) {
        // The user holds the window again, and this move ends with the zone of now.
        m_moveStart.zone = start.zone;
        return;
    }
    const PhosphorProtocol::WindowGeometryList zone = zoneGeometryFor(id);
    const LayoutTransactionEntry* const waiting =
        m_compositor->layoutTransactions().entryFor(m_compositor->shownTabFor(id));
    const auto isWaiting = [waiting](const QRect& rect) {
        return waiting && waiting->placeFrame == RectI{rect.x(), rect.y(), rect.width(), rect.height()};
    };
    if (!zone.isEmpty() && zone.constFirst().toRect() != start.zone && !isWaiting(zone.constFirst().toRect())) {
        applyWindowGeometries(zone, FrameCause::Reapply);
    }
}

PhosphorProtocol::WindowGeometryList PlacementController::zoneGeometryFor(ViewId id) const
{
    if (isPlacedByZone(id)) {
        const ViewId holder = tileHolderFor(id);
        for (const auto& entry : m_runtime->windowTracker()->getUpdatedWindowGeometries()) {
            if (resolveViewByWindowId(entry.windowId) == holder) {
                return {entry};
            }
        }
    }
    return {};
}

void PlacementController::layOutAgain(ViewId id)
{
    if (!m_runtime) {
        return;
    }
    const QString screenId = engineScreenForView(id);
    if (auto* const scrolling = m_runtime->scrollingService();
        scrolling && m_tilingHandler && m_tilingHandler->isScrollingScreen(screenId)) {
        scrolling->reapplyWindowGeometry(engineWindowIdForView(id));
    } else if (auto* const tiling = m_runtime->tilingService()) {
        tiling->retile(screenId);
    }
}

void PlacementController::handleViewMoveResizeFinished(ViewId id, bool isResize, bool cancelled)
{
    if (!isResize && m_compositor) {
        if (!cancelled) {
            cancelPendingOutputMove(id, /*markTouched=*/true, /*deferCrossingFromPreMove=*/true);
        } else {
            const ViewId holder = tileHolderFor(id);
            if (const auto it = m_pendingOutputMoves.find(holder.raw);
                it != m_pendingOutputMoves.end() && it->waitingForDragEnd) {
                it->waitingForDragEnd = false;
                if (!m_screenChangeHandler || !m_screenChangeHandler->isScreenChangeInProgress()) {
                    QMetaObject::invokeMethod(
                        this,
                        [this]() {
                            if (!m_screenChangeHandler || !m_screenChangeHandler->isScreenChangeInProgress()) {
                                executePendingOutputMoves();
                            }
                        },
                        Qt::QueuedConnection);
                }
            }
        }
    }
    const QScopedValueRollback<std::optional<bool>> moveEndGuard(
        m_moveEndCancelled, isResize ? std::optional<bool>{} : std::optional<bool>{cancelled});
    m_host.notifyWindowMoveResizeEnded(id, isResize);
    if (!isResize && !cancelled && engineScreenForView(id) != m_moveStart.engineScreenId) {
        endWaitingRules(id); // The user moved the window to another part of the output.
    }
    if (!cancelled) {
        queueFreeFrame(id, /*isFromUser=*/true);
    }
    if (m_compositor && !m_compositor->isViewVisibleOnActiveWorkspace(id)) {
        // The window lost its tag while the user held it, and the layouts of its workspace left it out.
        queueHiddenLayoutsOf(id);
    }
    if (!isResize && m_moveStart.floated && cancelled) {
        // Another move or resize of the window can begin at once.
        endHeldFloat(id, m_moveStart, cancelled);
    } else if (!isResize && m_moveStart.floated) {
        // The answer of the engine to the drop is queued, and it can give the window a zone.
        QMetaObject::invokeMethod(
            this,
            [this, id, start = m_moveStart]() {
                endHeldFloat(id, start, /*cancelled=*/false);
            },
            Qt::QueuedConnection);
    }

    // The next tab of a group shows only after the resized one has unmapped, see handleViewUnmapped().
    const ViewHot* const resized = m_compositor ? m_compositor->views().hot(id) : nullptr;
    const bool mapped = resized && resized->mapped;
    const bool missed = std::exchange(m_gestureMissedTile, false);
    const bool missedTile = missed && mapped;
    if (isResize && missed && !mapped) {
        m_unmappedWithMissedTile = id;
    }
    if (!isResize || !m_activeResizeSession.has_value() || m_activeResizeView != id) {
        if (isResize && missedTile) {
            // The engine takes the tile as applied, so it does not send the tile again on its own.
            layOutAgain(id);
        }
        return;
    }

    const auto session = *m_activeResizeSession;
    const auto preViews = std::move(m_preResizeViews);
    const auto finalFrames = std::move(m_lastProposedResizeFrames);
    m_activeResizeSession.reset();
    m_activeResizeView = {};
    m_preResizeViews.clear();
    m_pendingInteractiveResizeFrames.clear();
    m_lastProposedResizeFrames.clear();
    m_inFlightResizeTxId = 0;
    m_lastResizeTxFrame = 0;

    if (m_runtime && m_runtime->windowTracker()) {
        if (cancelled) {
            m_runtime->windowTracker()->cancelInteractiveResize(session);
            restoreLayoutBeforeResize(preViews, finalFrames, m_activeResizeOutput);
        } else {
            const std::uint64_t prevStarted = m_compositor ? m_compositor->layoutTransactions().startedCount() : 0;
            (void)m_runtime->windowTracker()->commitInteractiveResize(session, finalFrames);
            if (!m_skippedTiles.isEmpty()) {
                // The held tiles have the sizes from before the resize, so the engine gives all of them again.
                layOutAgain(id);
            }
            const bool commitStartedTx =
                m_compositor && m_compositor->layoutTransactions().startedCount() != prevStarted;
            if (!commitStartedTx && (!finalFrames.isEmpty() || !m_skippedTiles.isEmpty())) {
                QVector<PhosphorEngine::WindowFrameProposal> settled;
                settled.reserve(finalFrames.size());
                for (auto it = finalFrames.cbegin(); it != finalFrames.cend(); ++it) {
                    settled.push_back(PhosphorEngine::WindowFrameProposal{it.key(), it.value()});
                }
                (void)applyAtomicLayout(settled, /*resizing=*/false, m_activeResizeOutput);
            }
        }
    }
}

void PlacementController::handleWorkspaceChanged(WorkspaceId activeWorkspace)
{
    m_layoutModes.clear();
    noteShownWorkspaces();
    cancelActiveTouchpadGesture();
    // Report per-screen desktop switches BEFORE notifyWorkspaceChanged() so
    // VirtualDesktopManager::m_screenDesktopValues already holds the new
    // desktop when currentDesktopChanged / managedScreensChanged runs.
    // The row goes first: the change can come from the removal of a workspace, and the places are those of the new row.
    if (m_desktopBackend) {
        m_desktopBackend->notifyWorkspacesUpdated();
    }
    reportScreenDesktops();
    if (m_desktopBackend) {
        m_desktopBackend->notifyWorkspaceChanged(activeWorkspace);
    }
    m_host.notifyCurrentDesktopChanged(activeWorkspace);
    // The switch ends the tag that shows a window of another workspace.
    queueSkippedHiddenLayouts();
    const QSet<std::uint64_t> views = m_liveViews;
    for (const std::uint64_t raw : views) {
        // The refused float of this workspace comes back first, and the one of another workspace waits.
        if (!m_refusedFloats.contains(raw)) {
            takeFloatOfWorkspace(ViewId{raw});
        }
        reportRefusedFloat(ViewId{raw});
    }
    reevaluateAllWindowRules();
    queueZoneFrames();
    Q_EMIT workspaceChanged(activeWorkspace);
}

void PlacementController::reportScreenDesktops()
{
    auto* const wt = m_compositor && m_runtime ? m_runtime->windowTracker() : nullptr;
    if (!wt) {
        return;
    }
    // A copy: a report can lay windows out, and that can change the outputs.
    const std::vector<OutputId> outputs(m_compositor->outputs().ids().begin(), m_compositor->outputs().ids().end());
    for (const OutputId oid : outputs) {
        const OutputHot* const oh = m_compositor->outputs().hot(oid);
        const std::uint32_t desktop =
            oh && oh->enabled ? m_compositor->workspacePosition(m_compositor->activeWorkspaceForOutput(oid)) : 0;
        const QString sid = desktop > 0 ? screenIdForOutput(oid) : QString();
        if (!sid.isEmpty()) {
            wt->screenDesktopChanged(sid, static_cast<int>(desktop));
        }
    }
}

void PlacementController::noteShownWorkspaces()
{
    for (const OutputId oid : m_compositor->outputs().ids()) {
        if (const WorkspaceId shown = m_compositor->activeWorkspaceForOutput(oid); shown.isValid()) {
            m_usedWorkspaces.insert(shown.raw);
            if (WorkspaceId& before = m_shownWorkspaces[oid.raw]; before != shown) {
                before = shown;
                // The movement belongs to the strip that went away.
                forgetStrips(oid);
                m_compositor->noteStripChange(oid);
            }
        }
    }
}

void PlacementController::handleWorkspacesUpdated()
{
    m_layoutModes.clear();
    if (m_desktopBackend) {
        m_desktopBackend->notifyWorkspacesUpdated();
    }
    forgetOffOfRemovedWorkspaces();
    // The assignments moved with the row.
    m_layoutModes.clear();
    // The engine moved its numbers with the row. A workspace that went away while it showed has no number to move.
    reportScreenDesktops();
    applyModesOfMovedWorkspaces();
    // The windows of a workspace that went away can be on one that shows.
    // The order is that of windowIdsWithoutPlaceInView(), because the view of a strip can depend on it.
    const QSet<std::uint64_t> views = m_liveViews;
    for (const std::uint64_t raw : views) {
        if (const auto refused = m_refusedFloats.find(raw); refused != m_refusedFloats.end()) {
            // A window whose only choice was for the removed workspace moved, and it takes the choice along.
            const auto isGone = [this](const WantedFloat& wanted) {
                return !m_compositor->workspaces().alive(wanted.workspace);
            };
            if (!std::ranges::all_of(refused->wanted, isGone)) {
                std::erase_if(refused->wanted, isGone);
            }
            reportRefusedFloat(ViewId{raw});
        }
    }
    queueSkippedHiddenLayouts();
    Q_EMIT workspacesUpdated();
}

QStringList PlacementController::offEntries() const
{
    using Mode = PhosphorZones::AssignmentEntry::Mode;
    const auto* const settings = m_runtime ? m_runtime->settings() : nullptr;
    if (!settings) {
        return {};
    }
    QStringList entries = settings->disabledDesktops(Mode::Snapping);
    const QStringList tiling = settings->disabledDesktops(Mode::Autotile);
    const QStringList scrolling = settings->disabledDesktops(Mode::Scrolling);
    entries.removeIf([&](const QString& entry) {
        return !tiling.contains(entry) || !scrolling.contains(entry);
    });
    return entries;
}

QStringList PlacementController::outputEntriesOf(const QStringList& partEntries) const
{
    const QStringList off = offEntries();
    QStringList outputs;
    for (const QString& entry : partEntries) {
        const qsizetype slash = entry.lastIndexOf(QLatin1Char('/'));
        const QString output =
            PhosphorIdentity::VirtualScreenId::extractPhysicalId(entry.left(slash)) + entry.mid(slash);
        if (off.contains(output) && !partEntries.contains(output) && !outputs.contains(output)) {
            outputs.append(output);
        }
    }
    return outputs;
}

bool PlacementController::removeOffEntries(const QStringList& entries)
{
    if (entries.isEmpty()) {
        return true;
    }
    if (auto* const layouts = m_runtime->layoutManager()) {
        // The user can have repaired the file, and the store refuses each save until it is read again.
        layouts->rereadRulesAfterFailure();
    }
    return m_runtime->settings()->removeDisabledDesktops(entries);
}

QStringList PlacementController::offEntriesOf(const QStringList& screens, int desktop) const
{
    const QString suffix = QLatin1Char('/') + QString::number(desktop);
    QStringList screenIds = screens;
    // "Off" of the whole workspace names the output and its parts. When a part comes on, the output is not off.
    const QStringList off = offEntries();
    for (const QString& screenId : screens) {
        const QString output = PhosphorIdentity::VirtualScreenId::extractPhysicalId(screenId);
        if (!screenIds.contains(output) && off.contains(output + suffix)) {
            screenIds.append(output);
        }
    }
    QStringList entries;
    for (const QString& screenId : std::as_const(screenIds)) {
        // The settings also take the name of the connector for a screen.
        for (const QString& name : PhosphorScreens::ScreenIdentity::variantsFor(screenId)) {
            entries.append(name + suffix);
        }
    }
    return entries;
}

void PlacementController::forgetOffOfRemovedWorkspaces()
{
    if (!m_running || !m_compositor) {
        return;
    }
    const std::size_t rowSize = m_compositor->orderedWorkspaces().size();
    const std::size_t oldRowSize = std::exchange(m_rowSize, rowSize);
    const auto isGone = [this](std::uint64_t raw) {
        return !m_compositor->workspaces().alive(WorkspaceId{raw});
    };
    const bool wasOneOff = std::erase_if(m_offWorkspaces, isGone) > 0;
    const bool wasOneUsed = std::erase_if(m_usedWorkspaces, isGone) > 0;
    std::erase_if(m_unsavedModeWorkspaces, [&](const auto& unsaved) {
        return isGone(unsaved.first);
    });
    std::erase_if(m_givenModes, [&](const auto& given) {
        return isGone(given.first);
    });
    std::erase_if(m_waitingModes, [&](const auto& waiting) {
        return isGone(waiting.first);
    });
    std::erase_if(m_outputOfWorkspace, [&](const auto& output) {
        return isGone(output.first);
    });
    std::erase_if(m_givenOff, [&](const auto& given) {
        return isGone(given.first);
    });
    noteShownWorkspaces();
    // After a restart, a workspace that is off can come later. A spare workspace that goes away keeps its "off" for it.
    if (rowSize >= oldRowSize || !(wasOneOff || wasOneUsed)) {
        return;
    }
    if (auto* const layouts = m_runtime->layoutManager()) {
        // The user can have repaired the file, and the list below starts from its entries.
        layouts->rereadRulesAfterFailure();
    }
    // The engine keeps the settings of a number that no workspace has now, and the next workspace would get them.
    QStringList stale = offEntries();
    stale.removeIf([&](const QString& entry) {
        const qsizetype slash = entry.lastIndexOf(QLatin1Char('/'));
        const std::size_t number = entry.mid(slash + 1).toULongLong();
        return number <= rowSize || number > oldRowSize
            || !(wasOneOff || PhosphorIdentity::VirtualScreenId::isVirtual(entry.left(slash)));
    });
    stale.append(outputEntriesOf(stale));
    if (!removeOffEntries(stale)) {
        qCWarning(lcPhosphorPlacement) << "The engine cannot save the end of off of a removed workspace";
    }
}

bool PlacementController::handleWorkspaceLayoutModeChanged(WorkspaceId workspace, bool chosen)
{
    if (!applyWorkspaceLayoutMode(workspace, chosen ? ModeChange::Chosen : ModeChange::Restored)) {
        return false;
    }
    Q_EMIT workspaceLayoutModeChanged(workspace);
    return true;
}

ViewId PlacementController::tileHolderFor(ViewId id) const
{
    const ViewHot* const vh = m_compositor ? m_compositor->views().hot(id) : nullptr;
    const TabGroupCold* const group = vh ? m_compositor->tabGroups().cold(vh->tabGroup) : nullptr;
    return group && !group->views.empty() ? group->views.front() : id;
}

ViewId PlacementController::tiledWindowFor(ViewId id) const
{
    const auto hasTile = [this](ViewId view) {
        const EnginePlace place = enginePlaceFor(view);
        return place.isHeld && place.isTiling() && m_compositor->isViewVisibleOnActiveWorkspace(view);
    };
    // The count ends a ring of parents.
    ViewId window = id;
    for (std::size_t i = 0; m_compositor && window.isValid() && i < m_compositor->views().size(); ++i) {
        if (hasTile(window)) {
            return window;
        }
        window = m_compositor->windowBlockedBy(window);
    }
    return id;
}

bool PlacementController::leftGroupWithTileOn(ViewId id, const QString& screen) const
{
    const ViewHot* const vh = m_compositor ? m_compositor->views().hot(id) : nullptr;
    if (!vh || vh->tabGroup.isValid()) {
        return false;
    }
    // The holders are those of before until the change of the group arrives.
    if (m_tileHolders.contains(id.raw)) {
        return true;
    }
    const bool heldTile = std::find(m_tileHolders.cbegin(), m_tileHolders.cend(), id.raw) != m_tileHolders.cend();
    if (!heldTile) {
        return false;
    }
    const EnginePlace place = enginePlaceFor(id);
    return place.isHeld && place.isTiling()
        && (place.screenId == screen || PhosphorIdentity::VirtualScreenId::samePhysical(place.screenId, screen));
}

QString PlacementController::engineWindowIdForView(ViewId id) const
{
    return canonicalIdForView(tileHolderFor(id));
}

void PlacementController::openInEngine(ViewId id)
{
    const ViewHot* const vh = m_compositor ? m_compositor->views().hot(id) : nullptr;
    if (!vh || !m_runtime || !m_runtime->tilingService() || !m_liveViews.contains(id.raw) || !vh->mapped || vh->floating
        || m_compositor->isEffectiveDialog(vh->toplevel)) {
        return;
    }
    const QString canonicalId = canonicalIdForView(id);
    const QString screenId = engineScreenForView(id);
    if (canonicalId.isEmpty() || screenId.isEmpty()) {
        return;
    }
    const QSize minSize = minSizeForEngines(id);
    if (m_tilingHandler) {
        // A hold of the engine that had the window before says nothing about this one.
        m_tilingHandler->setFullscreenHold(canonicalId, false);
    }
    if (m_tilingHandler && m_tilingHandler->isManagedScreen(screenId)) {
        (void)m_tilingHandler->notifyWindowOpened(canonicalId, screenId, minSize, /*focusEligible=*/false);
        syncTiledStates();
    } else {
        m_runtime->tilingService()->windowOpened(canonicalId, screenId, minSize.width(), minSize.height());
    }
    if (m_compositor->isViewFullscreen(m_compositor->shownTabFor(id))) {
        // The engine keeps the place and gives it back when the window leaves fullscreen.
        if (auto* const scrolling = m_runtime->scrollingService();
            scrolling && scrolling->setWindowFullscreenFloat(canonicalId, screenId, true) && m_tilingHandler) {
            m_tilingHandler->setFullscreenHold(canonicalId, true);
        }
    }
}

void PlacementController::setEngineFullscreenHold(ViewId id, bool held)
{
    auto* const scrolling = m_runtime ? m_runtime->scrollingService() : nullptr;
    if (!scrolling || !m_compositor || !m_compositor->views().cold(id)) {
        return;
    }
    const QString canonicalId = engineWindowIdForView(id);
    const QString screenId = engineScreenForView(id);
    if (held) {
        if (scrolling->setWindowFullscreenFloat(canonicalId, screenId, true) && m_tilingHandler) {
            m_tilingHandler->setFullscreenHold(canonicalId, true);
        }
        return;
    }
    if (m_tilingHandler && m_tilingHandler->isFullscreenHeld(canonicalId)) {
        m_tilingHandler->setFullscreenHold(canonicalId, false);
        const bool returned = scrolling->setWindowFullscreenFloat(canonicalId, screenId, false);
        const ViewHot* const vh = m_compositor->views().hot(id);
        const bool isFloating = (vh && vh->floating)
            || (m_runtime->windowTracker() && m_runtime->windowTracker()->isWindowFloating(canonicalId));
        if (!returned && !isFloating) {
            scrolling->reapplyWindowGeometry(canonicalId);
        }
    } else if (m_tileHolders.contains(id.raw)) {
        // The tab joined its group while it was fullscreen, so the tile was never held.
        scrolling->reapplyWindowGeometry(canonicalId);
    }
    scrolling->clearWindowedFullscreen(canonicalId);
}

void PlacementController::announceOpenWindows(const QSet<QString>& screens, const QSet<std::uint64_t>& onlyViews)
{
    if (!m_compositor || !m_runtime || !m_tilingHandler) {
        return;
    }
    // An announce can restack the views, so the loop goes over a copy.
    const std::vector<ViewId> stackingSnapshot(m_compositor->stackingOrder().begin(),
                                               m_compositor->stackingOrder().end());
    auto* const wt = m_runtime->windowTracker();
    const QStringList scrollingScreens =
        m_runtime->scrollingService() ? m_runtime->scrollingService()->scrollingScreens() : QStringList{};
    bool opened = false;
    for (const ViewId vid : stackingSnapshot) {
        if (!m_liveViews.contains(vid.raw) || (!onlyViews.isEmpty() && !onlyViews.contains(vid.raw))) {
            continue;
        }
        const ViewHot* const vh = m_compositor->views().hot(vid);
        const ViewCold* const vc = m_compositor->views().cold(vid);
        if (!vh || !vc || !vh->mapped || m_compositor->isEffectiveDialog(vh->toplevel)
            || m_tileHolders.contains(vid.raw)
            || !m_compositor->isViewVisibleOnActiveWorkspace(m_compositor->shownTabFor(vid))) {
            continue;
        }
        // A hidden first tab can be on another output than its group.
        const QString screenId = engineScreenForView(vid);
        if (screenId.isEmpty() || !screens.contains(screenId) || !m_tilingHandler->isManagedScreen(screenId)) {
            continue;
        }
        if (scrollingScreens.contains(screenId) && m_compositor->isViewMaximized(vid) && waitsForAppId(vid)) {
            continue; // As in handleViewMapped()
        }
        const QString canonicalId = canonicalIdForView(*vc);
        // The tiled marks can come from the engine that had the screen before, so ask the one that has it now.
        const auto* const owner =
            scrollingScreens.contains(screenId) ? m_runtime->scrollEngine() : m_runtime->autotileEngine();
        if (canonicalId.isEmpty() || !owner || !wt || !wt->service() || wt->isWindowFloating(canonicalId)) {
            continue;
        }
        // Each mode has its own float, and the engine knows it. A mode that knows nothing of the window starts from
        // snapping. So the engine hears of a window that floats too, and floats it again itself.
        // The tiling engine can have the tile already, from the order of the windows before.
        const bool hasTile = owner->isWindowTracked(canonicalId);
        if (!hasTile) {
            (void)m_tilingHandler->clearWindowTiledAllScreens(canonicalId);
            storeOwnFrame(vid);
        }
        if (vh->floating && !isRefusedFloat(vid)) {
            // The engine must know that the float ended, or it does not tell of the next one.
            (void)wt->relayWindowFloatingChanged(canonicalId, /*floating=*/false, screenId);
            applyEngineFloatingState(vid, /*isFloating=*/false);
        }
        if (isRefusedFloat(vid)) {
            // The user floated the window in this mode, and no engine heard of it.
            reportRefusedFloat(vid);
            continue;
        }
        if (hasTile) {
            continue;
        }
        if (wantedFloatNow(vid)) {
            // The user ended the float of snapping, and snapping has not heard of it. The engine starts from that
            // float and then knows the window, so the end must count for this mode too.
            holdRefusedFloat(vid, /*isFloating=*/false, /*isForAll=*/false);
        }
        openInEngine(vid);
        dropUsedRecord();
        opened = true;
        if (m_refusedFloats.contains(vid.raw)) {
            reportRefusedFloat(vid); // The user can have ended the float that the engine still has.
        }
    }
    // Each open makes its window the current one of the engine, so the last one is current now. The window that has the
    // focus must be the current one: a scrolling screen shows the column of that window. The engine has no tile for a
    // modal dialog, so the window that it blocks counts.
    const ViewId active = tiledWindowFor(m_compositor->activeView());
    if (auto* const tiling = m_runtime->tilingService(); tiling && opened && m_compositor->views().cold(active)) {
        const QString screenId = engineScreenForView(active);
        // The engine makes this window its current one, so it must be one that shows.
        if (screens.contains(screenId) && m_compositor->isViewVisibleOnActiveWorkspace(active)) {
            tiling->notifyWindowFocused(engineWindowIdForView(active), screenId);
        }
    }
}

void PlacementController::restorePlaces(const QSet<QString>& screens)
{
    announceOpenWindows(screens);
    auto* const tiling = m_runtime ? m_runtime->tilingService() : nullptr;
    for (const QString& screenId : screens) {
        if (tiling && m_tilingHandler && m_tilingHandler->isManagedScreen(screenId)
            && !m_tilingHandler->isScrollingScreen(screenId)) {
            tiling->retile(screenId);
        }
    }
    syncTiledStates();
}

void PlacementController::takeWaitingZoneOfClosedTab(const QString& windowId, const QString& closedId,
                                                     const ViewHot& vh)
{
    auto* const service = m_runtime->windowTracker()->service();
    const auto record = service->placementStore().peekExact(closedId);
    const QString snapId = PhosphorEngine::WindowPlacement::snapEngineId();
    PhosphorEngine::EngineSlot slot = record ? record->slotFor(snapId) : PhosphorEngine::EngineSlot{};
    if (slot.isEmpty()) {
        return;
    }
    const auto waits = [&](int desktop) {
        const WorkspaceLayoutMode mode =
            cachedLayoutMode(m_compositor->workspaceAtPosition(static_cast<std::uint32_t>(desktop)), record->screenId);
        // A float in a tiling mode is one of that mode only, and ends with it. On a workspace that is off, a float is
        // still the one of snapping.
        return mode != WorkspaceLayoutMode::Snap && (!vh.floating || isTilingMode(mode));
    };
    slot.zonesByDesktop.removeIf([&waits](const auto& entry) {
        return !waits(entry.key());
    });
    int desktop = record->virtualDesktop;
    if (!waits(desktop)) {
        if (slot.zonesByDesktop.isEmpty()) {
            return;
        }
        // The state of the record is that of a workspace that snaps now. The zones of the others wait.
        const auto first = slot.zonesByDesktop.constBegin();
        desktop = first.key();
        slot.state = PhosphorEngine::WindowPlacement::stateSnapped();
        slot.zoneIds = first.value();
    }
    PhosphorEngine::WindowPlacement place;
    place.windowId = windowId;
    place.appId = service->currentAppIdFor(windowId);
    place.screenId = record->screenId;
    place.virtualDesktop = desktop;
    place.activity = record->activity;
    place.engines.insert(snapId, slot);
    if (!vh.hasTileGeometry && !vh.hasZoneFrame) {
        // Nothing marks the frame of the group as that of a zone any more, so the free frame of the group is only here.
        place.freeGeometryByScreen = record->freeGeometryByScreen;
    }
    if (service->placementStore().record(place)) {
        service->markDirty(PhosphorPlacement::WindowTrackingService::DirtyWindowPlacements);
    }
}

void PlacementController::takeZoneOfClosedTab(ViewId id, ViewId closed)
{
    auto* const windows = m_runtime->windowTracker();
    auto* const snap = windows ? windows->snapEngine() : nullptr;
    // A hidden tab does not move with its group.
    const ViewHot* const vh = m_compositor->views().hot(m_compositor->shownTabFor(id));
    // The engine keeps the first ID of a window, also when the application changes its name later.
    const QString closedId = snap ? windows->service()->canonicalizeForLookup(canonicalIdForView(closed)) : QString();
    const QString canonicalId = canonicalIdForView(id);
    if (!snap || !vh || closedId.isEmpty() || canonicalId.isEmpty()) {
        return;
    }
    takeWaitingZoneOfClosedTab(canonicalId, closedId, *vh);
    // The engine refuses a float on a hidden workspace, and still has the zone then.
    if (vh->floating) {
        // The tiling engine ends its float when the workspace snaps again, so it must know the one of this tab.
        const QString screenId = engineScreenForView(id);
        if (workspaceOfGroup(id) != m_compositor->activeWorkspaceForOutput(vh->output)) {
            if (isTilingMode(layoutModeOfGroup(id))) {
                holdRefusedFloat(id, /*isFloating=*/true, /*isForAll=*/false);
            }
        } else if (isManagedScreen(screenId)) {
            floatOnScreen(id, screenId);
        }
        return;
    }
    // A window on several workspaces can have a zone on each of them, and the one in view can have none.
    struct Place
    {
        PhosphorEngine::PlacementStateKey key;
        QStringList zones;
        bool isMinimized = false;
    };
    std::vector<Place> places;
    for (const PhosphorSnapEngine::SnapState* const state : snap->allSnapStates()) {
        const auto key = snap->keyForState(state);
        // The engine floats a minimized window and keeps its zone for the end of that state.
        const bool isFloating = state->isFloating(closedId);
        const bool isMinimized = isFloating && state->isMinimizeFloat(closedId);
        const QStringList zones = isMinimized ? state->preFloatZones(closedId) : state->zonesForWindow(closedId);
        if (key && !zones.isEmpty() && isFloating == isMinimized && snap->holdsWindowInState(closedId, state)
            && cachedLayoutMode(m_compositor->workspaceAtPosition(static_cast<std::uint32_t>(key->desktop)),
                                key->screenId)
                == WorkspaceLayoutMode::Snap) {
            places.push_back({*key, zones, isMinimized});
        }
    }
    for (const Place& place : places) {
        snap->commitMultiZoneSnap(canonicalId, place.zones, place.key.screenId,
                                  PhosphorEngine::SnapIntent::AutoReplaced, place.key.desktop);
    }
    // After all zones: the zone of a second workspace ends a float of the first one.
    if (const auto minimized = std::ranges::find_if(places, &Place::isMinimized); minimized != places.end()) {
        windows->setWindowFloatingForScreen(canonicalId, minimized->key.screenId, /*floating=*/true);
    }
    // A window on every workspace also needs its own state on the one in view. Without it, the zone of a hidden
    // workspace counts there. The pass sends a zone in view to the window again, which would end a size of the user.
    const auto shownDesktop =
        static_cast<int>(m_compositor->workspacePosition(m_compositor->activeWorkspaceForOutput(vh->output)));
    if (vh->sticky && !places.empty() && !std::ranges::contains(places, shownDesktop, [](const Place& place) {
            return place.key.desktop;
        })) {
        PhosphorEngine::DesktopSpan everywhere;
        everywhere.known = true;
        everywhere.sticky = true;
        m_runtime->tilingService()->reconcileWindowMembership(canonicalId, everywhere);
    }
}

void PlacementController::syncTabGroupTiles()
{
    if (!m_running || !m_compositor || !m_runtime || !m_runtime->tilingService()) {
        return;
    }
    QHash<std::uint64_t, std::uint64_t> next;
    for (const TabGroupId gid : m_compositor->tabGroups().ids()) {
        const TabGroupCold* const group = m_compositor->tabGroups().cold(gid);
        for (std::size_t i = 1; group && i < group->views.size(); ++i) {
            next.insert(group->views[i].raw, group->views.front().raw);
        }
    }
    const QHash<std::uint64_t, std::uint64_t> previous = std::exchange(m_tileHolders, next);
    // The engine has the state and the workspaces of the group for its first tab. A tab that is alone now, or that is
    // the first one now, has its own again before it opens in the engine.
    QSet<std::uint64_t> members;
    for (auto it = previous.cbegin(); it != previous.cend(); ++it) {
        members << it.key() << it.value();
    }
    for (const std::uint64_t raw : std::as_const(members)) {
        if (!next.contains(raw) && m_liveViews.contains(raw)) {
            publishViewMetadata(ViewId{raw});
        }
    }
    for (auto it = previous.cbegin(); it != previous.cend(); ++it) {
        if (next.contains(it.key())) {
            continue;
        }
        const ViewId id{it.key()};
        const ViewId oldHolder{it.value()};
        if (const auto refused = m_refusedFloats.constFind(oldHolder.raw); refused != m_refusedFloats.cend()) {
            const RefusedFloat ofGroup = *refused; // The tab was in the group when the user chose for it.
            m_refusedFloats.insert(id.raw, ofGroup);
        }
        openInEngine(id);
        // The first tab left its group or closes, and this tab stays: it takes the tile in place. A scrolling
        // strip has no swap of two windows, so there the tab opens as a new column.
        const ViewHot* const oldHot = m_compositor->views().hot(oldHolder);
        const ViewHot* const vh = m_compositor->views().hot(id);
        const bool isClosed = !oldHot || !oldHot->mapped;
        if (isClosed) {
            takeZoneOfClosedTab(id, oldHolder);
        }
        if (vh && vh->floating && !vh->floatsWithoutChoice && !m_compositor->isEffectiveDialog(vh->toplevel)
            && !isTilingMode(layoutModeOfGroup(id))) {
            // The user floated the group, so that is the state of this tab too. Snapping knows only the first tab.
            const QString tabId = canonicalIdForView(id);
            auto* const windows = m_runtime->windowTracker();
            if (auto* const snap = windows ? windows->snapEngine() : nullptr;
                snap && windows->isWindowFloating(tabId)) {
                snap->setUserFloat(tabId, true);
            } else if (windows) {
                // The window stays where it is. This tab can be the hidden first one of a group with other tabs.
                const ViewId shown = m_compositor->shownTabFor(id);
                noteFreeFrame(shown, /*isFromUser=*/false);
                const QScopedValueRollback<ViewId> placed(m_placedFloat, shown);
                reportChoice(id, /*isFloating=*/true, /*isForAll=*/false);
            }
        }
        const bool takesTile = isClosed || (vh && vh->tabGroup.isValid());
        const QString screenId = engineScreenForView(id);
        if (auto* const tiles = m_runtime->autotileService(); tiles && takesTile && m_tilingHandler
            && m_tilingHandler->isManagedScreen(screenId) && !m_tilingHandler->isScrollingScreen(screenId)) {
            const QString oldId = canonicalIdForView(oldHolder);
            if (const auto* const engine = m_runtime->autotileEngine();
                engine && !oldId.isEmpty() && engine->isWindowTiled(oldId)) {
                tiles->swapWindows(canonicalIdForView(id), oldId);
            }
        }
        // The hold of a fullscreen tab goes with the tab.
        if (oldHot && oldHot->mapped && m_compositor->isViewFullscreen(id)
            && !m_compositor->isViewFullscreen(m_compositor->shownTabFor(oldHolder))) {
            const QString oldId = canonicalIdForView(oldHolder);
            auto* const scrolling = m_runtime->scrollingService();
            if (scrolling && m_tilingHandler && m_tilingHandler->isFullscreenHeld(oldId)) {
                m_tilingHandler->setFullscreenHold(oldId, false);
                (void)scrolling->setWindowFullscreenFloat(oldId, engineScreenForView(oldHolder), false);
            }
        }
    }
    for (auto it = next.cbegin(); it != next.cend(); ++it) {
        // The group has the state of its first tab.
        m_refusedFloats.remove(it.key());
        m_floatsOfBefore.remove(it.key());
        if (previous.contains(it.key())) {
            continue;
        }
        const ViewId id{it.key()};
        const QString canonicalId = canonicalIdForView(id);
        if (canonicalId.isEmpty() || !m_liveViews.contains(id.raw)) {
            continue;
        }
        if (m_tilingHandler) {
            m_tilingHandler->cleanupWindow(canonicalId);
        }
        m_reportedMinSizes.remove(id.raw);
        auto* const service = m_runtime->windowTracker() ? m_runtime->windowTracker()->service() : nullptr;
        const auto before = service ? service->placementStore().peekExact(canonicalId) : std::nullopt;
        // The group has the zone of its first tab. A zone of this tab would pull the group away later.
        if (auto* const snap = m_runtime->windowTracker() ? m_runtime->windowTracker()->snapEngine() : nullptr) {
            snap->uncommitSnap(canonicalId);
            // A tab that is on several workspaces can have a zone on each of them, and a zone can wait in the record.
            // The engine floats a minimized window and gives it the zone back when that state ends.
            for (PhosphorSnapEngine::SnapState* const state : snap->allSnapStates()) {
                (void)state->unassignWindow(canonicalId);
                if (state->isMinimizeFloat(canonicalId)) {
                    state->setFloating(canonicalId, false);
                    state->clearPreFloatZone(canonicalId);
                }
                // Snapping keeps a window without a zone as a float. That one is no choice of the user any more.
                if (state->isFloating(canonicalId)) {
                    (void)state->setUserFloat(canonicalId, false);
                }
            }
            service->clearSuspensionFloat(canonicalId);
            service->releaseEngineSlot(canonicalId, snap->engineId());
        }
        publishViewMetadata(id);
        m_runtime->tilingService()->windowClosed(canonicalId);
        // The tab has the frame of its group already. The engine takes that for the own frame of a tab that floated.
        if (auto record = service ? service->placementStore().peekExact(canonicalId) : std::nullopt) {
            const auto own = before ? before->freeGeometryByScreen : decltype(record->freeGeometryByScreen){};
            if (record->freeGeometryByScreen != own) {
                record->freeGeometryByScreen = own;
                (void)service->placementStore().clear(canonicalId);
                (void)service->placementStore().record(*record);
            }
        }
        // A float of this tab from before would come back when the tab leaves the group. The engine still knows the
        // window there, because the group ended the float in each mode.
        if (auto* const tracker = m_runtime->windowTracker(); tracker && tracker->service()) {
            for (const PhosphorEngine::PlacementEngineBase* const engine :
                 std::array<const PhosphorEngine::PlacementEngineBase*, 3>{
                     tracker->snapEngine(), m_runtime->autotileEngine(), m_runtime->scrollEngine()}) {
                const auto record = engine ? tracker->service()->placementStore().peekExact(canonicalId) : std::nullopt;
                if (!record) {
                    continue;
                }
                const auto places = record->slotFor(engine->engineId()).placeByContext;
                const bool isSnapping = engine == tracker->snapEngine();
                for (auto place = places.cbegin(); place != places.cend(); ++place) {
                    if (isSnapping ? place->isFloatOfUser() : place->isFloat) {
                        tracker->service()->recordPlace(
                            canonicalId, engine->engineId(), record->screenId, place.key(),
                            PhosphorEngine::DesktopPlace{isSnapping, {}, /*unchosen=*/isSnapping});
                    }
                }
                tracker->service()->releaseEngineSlot(canonicalId, engine->engineId());
            }
        }
    }
}

void PlacementController::handleTabGroupsChanged()
{
    const QHash<std::uint64_t, std::uint64_t> previousHolders = m_tileHolders;
    syncTabGroupTiles();
    if (m_running && m_compositor && !m_pendingOutputMoves.isEmpty()) {
        const QList<std::uint64_t> pendingHolders = m_pendingOutputMoves.keys();
        for (const std::uint64_t oldHolderRaw : pendingHolders) {
            const auto pendingIt = m_pendingOutputMoves.find(oldHolderRaw);
            if (pendingIt == m_pendingOutputMoves.end()) {
                continue;
            }
            const ViewId oldHolder{oldHolderRaw};
            const ViewHot* const oldVh = m_compositor->views().hot(oldHolder);
            const bool oldAliveMapped = oldVh && oldVh->mapped;
            if (oldAliveMapped) {
                const ViewId newHolder = tileHolderFor(oldHolder);
                if (newHolder.isValid() && newHolder != oldHolder) {
                    transferPendingOutputMove(oldHolder, newHolder);
                } else {
                    const ViewId movedTab = pendingIt->movedTab;
                    const ViewHot* const movedVh = movedTab.isValid() ? m_compositor->views().hot(movedTab) : nullptr;
                    if (!movedVh || !movedVh->mapped || tileHolderFor(movedTab) != oldHolder) {
                        pendingIt->movedTab = m_compositor->shownTabFor(oldHolder);
                    }
                }
                continue;
            }
            ViewId survivor;
            const ViewId movedTab = pendingIt->movedTab;
            if (movedTab.isValid() && movedTab != oldHolder) {
                if (const ViewHot* const movedVh = m_compositor->views().hot(movedTab); movedVh && movedVh->mapped) {
                    survivor = movedTab;
                }
            }
            if (!survivor.isValid()) {
                for (auto prevIt = previousHolders.cbegin(); prevIt != previousHolders.cend(); ++prevIt) {
                    if (prevIt.value() == oldHolderRaw && prevIt.key() != oldHolderRaw) {
                        const ViewId candidate{prevIt.key()};
                        if (const ViewHot* const candVh = m_compositor->views().hot(candidate);
                            candVh && candVh->mapped) {
                            survivor = candidate;
                            break;
                        }
                    }
                }
            }
            if (survivor.isValid()) {
                const ViewId newHolder = tileHolderFor(survivor);
                if (newHolder.isValid() && newHolder != oldHolder) {
                    transferPendingOutputMove(oldHolder, newHolder);
                    if (const auto movedIt = m_pendingOutputMoves.find(newHolder.raw);
                        movedIt != m_pendingOutputMoves.end()) {
                        movedIt->movedTab = m_compositor->shownTabFor(newHolder);
                    }
                }
            }
        }
    }
    if (m_running && m_compositor && m_screenChangeHandler && !previousHolders.isEmpty()) {
        QSet<std::uint64_t> prevGroupMembers;
        prevGroupMembers.reserve(previousHolders.size() * 2);
        for (auto it = previousHolders.cbegin(); it != previousHolders.cend(); ++it) {
            prevGroupMembers.insert(it.key());
            prevGroupMembers.insert(it.value());
        }
        for (const std::uint64_t raw : std::as_const(prevGroupMembers)) {
            const ViewId tab{raw};
            const ViewId curHolder = tileHolderFor(tab);
            if (!curHolder.isValid() || !m_pendingOutputMoves.contains(curHolder.raw)) {
                m_screenChangeHandler->clearUserOutputMove(PhosphorHost::toWindowId(tab));
            }
        }
    }
    if (m_running && m_compositor && m_runtime) {
        const QList<std::uint64_t> holders = m_tileHolders.values();
        const QSet<std::uint64_t> groups(holders.cbegin(), holders.cend());
        for (const std::uint64_t raw : groups) {
            const ViewId holder{raw};
            if (!m_liveViews.contains(raw)) {
                continue;
            }
            publishViewMetadata(holder);
            endFloatOfBefore(holder); // Another tab can show instead of a fullscreen one.
            takeFloatLeftByMinimize(holder);
            // Another tab can show now. The tile is held only while the tab that shows is fullscreen.
            const bool fullscreen = m_compositor->isViewFullscreen(m_compositor->shownTabFor(holder));
            if (m_tilingHandler && m_tilingHandler->isFullscreenHeld(canonicalIdForView(holder)) != fullscreen) {
                setEngineFullscreenHold(holder, fullscreen);
            }
        }
        // The strip has the state of the tab that shows, also when only one tab is left.
        QSet<std::uint64_t> stripHolders = groups;
        for (const std::uint64_t raw : previousHolders) {
            stripHolders.insert(raw);
        }
        QSet<std::uint64_t> screenSyncViews = stripHolders;
        for (auto it = previousHolders.cbegin(); it != previousHolders.cend(); ++it) {
            if (!m_tileHolders.contains(it.key())) {
                screenSyncViews.insert(it.key());
            }
        }
        for (const std::uint64_t raw : std::as_const(screenSyncViews)) {
            if (!m_liveViews.contains(raw)) {
                continue;
            }
            const ViewId shown = m_compositor->shownTabFor(ViewId{raw});
            if (!m_liveViews.contains(shown.raw)) {
                continue;
            }
            const QString currentScreen = screenIdForView(shown);
            if (currentScreen.isEmpty()) {
                continue;
            }
            const QString prevScreen = m_viewLastScreen.value(shown.raw);
            const bool isNewScreen = (currentScreen != prevScreen);
            const bool screenChanged = isNewScreen && !prevScreen.isEmpty();
            if (isNewScreen) {
                m_viewLastScreen.insert(shown.raw, currentScreen);
            }
            if (screenChanged) {
                m_host.notifyWindowChanged(shown, PhosphorCompositor::WindowChangeFlags::Output);
            }
            if (isNewScreen) {
                updateWaitingRules(shown);
            }
            if (screenChanged) {
                const QString pendingEngine = takePendingEngineScreen(shown, currentScreen, &previousHolders);
                if (pendingEngine == currentScreen) {
                    // Engine-initiated layout transaction already accounts for the destination screen.
                } else if (m_screenChangeHandler && m_screenChangeHandler->isScreenChangeInProgress()) {
                    const ViewId shownHolder = tileHolderFor(shown);
                    if (!hasActiveUserOutputOrder(shownHolder) && !m_pendingOutputMoves.contains(shownHolder.raw)) {
                        m_screenChangeHandler->deferCrossing(PhosphorHost::toWindowId(shown), prevScreen);
                    }
                } else if (!m_dragTracker || m_dragTracker->draggedWindow() != PhosphorHost::toWindowId(shown)) {
                    handleWindowScreenCrossing(shown, prevScreen, currentScreen);
                }
            }
            if (m_compositor && m_liveViews.contains(shown.raw)
                && (screenChanged || m_ruleScreens.value(shown.raw) != engineScreenForView(shown))) {
                evaluateWindowRules(shown, /*isInitialOpen=*/false);
            }
            const ViewHot* const shownVh = m_compositor->views().hot(shown);
            if (const TabGroupCold* const group =
                    shownVh ? m_compositor->tabGroups().cold(shownVh->tabGroup) : nullptr) {
                for (const ViewId member : group->views) {
                    if (member == shown || m_compositor->layoutTransactions().entryFor(member)) {
                        continue;
                    }
                    m_pendingEngineScreen.remove(member.raw);
                }
            }
        }
        for (const std::uint64_t raw : std::as_const(stripHolders)) {
            if (!m_liveViews.contains(raw)) {
                continue;
            }
            const ViewId shown = m_compositor->shownTabFor(ViewId{raw});
            // A fullscreen tab gets no layout, so it can have missed a change of its column. The next layout after the
            // fullscreen state has it. When the states agree, the strip only hears which tab shows.
            const auto* const strip =
                m_runtime ? qobject_cast<PhosphorEngine::ScrollEngineBase*>(m_runtime->scrollEngine()) : nullptr;
            if (strip && m_compositor->isViewFullscreen(shown)
                && strip->isInColumnMaximizedToEdges(engineWindowIdForView(shown))
                    != m_compositor->isViewMaximized(shown)) {
                continue;
            }
            (void)giveMaximizeToStrip(shown);
        }
        // The tab that showed before can have kept its group out of the layout, also when it left the group.
        const auto keptOut = [this](std::uint64_t raw) {
            const ViewHot* const vh = m_compositor->views().hot(ViewId{raw});
            return vh
                && (vh->minimized || m_compositor->isViewFullscreen(ViewId{raw})
                    || m_compositor->isViewMaximized(ViewId{raw}));
        };
        QSet<QString> screens;
        for (const auto& map : {previousHolders, m_tileHolders}) {
            for (auto it = map.cbegin(); it != map.cend(); ++it) {
                if (keptOut(it.key()) || keptOut(it.value())) {
                    screens.insert(engineScreenForView(ViewId{it.key()}));
                    screens.insert(engineScreenForView(ViewId{it.value()}));
                }
            }
        }
        screens.remove(QString());
        if (!screens.isEmpty()) {
            restorePlaces(screens);
        }
        // A tab without the tag can show now. When the tab that showed closes, the next one has the old frame too.
        queueSkippedHiddenLayouts();
        renameEngineDrag();
    }
    queueZoneFrames();
    Q_EMIT tabGroupsChanged();
}

void PlacementController::handlePortalsChanged()
{
    Q_EMIT portalsChanged();
}

void PlacementController::handleScratchpadsChanged()
{
    Q_EMIT scratchpadsChanged();
}

WorkspaceLayoutMode PlacementController::runningLayoutMode(WorkspaceId workspace) const
{
    const WorkspaceHot* const wh = m_compositor ? m_compositor->workspaces().hot(workspace) : nullptr;
    if (!wh) {
        return WorkspaceLayoutMode::Default;
    }
    return runningLayoutMode(workspace, wh->output.isValid() ? wh->output : m_compositor->primaryOutput());
}

WorkspaceLayoutMode PlacementController::runningLayoutMode(WorkspaceId workspace, OutputId output) const
{
    return runningLayoutMode(workspace, screenIdForOutput(output));
}

static QString algorithmFor(const PhosphorZones::LayoutRegistry& layouts, const QString& screenId,
                            std::uint32_t position)
{
    return layouts.assignmentEntryForScreen(screenId, static_cast<int>(position), {}).tilingAlgorithm;
}

/// The engine tiles no window of a tiled context that has no algorithm and gets no default.
static bool tilesContext(const PhosphorZones::LayoutRegistry& layouts, const PhosphorEngineRuntime::Settings& settings,
                         const QString& screenId, std::uint32_t position)
{
    return !algorithmFor(layouts, screenId, position).isEmpty()
        || (settings.defaultAutotileAlgorithm() != PhosphorZones::NoTilingAlgorithm
            && !layouts.isDefaultAssignmentSuppressedForContext(screenId, static_cast<int>(position), {}));
}

WorkspaceLayoutMode PlacementController::runningLayoutMode(WorkspaceId workspace, const QString& screenId) const
{
    const WorkspaceHot* const wh = m_compositor ? m_compositor->workspaces().hot(workspace) : nullptr;
    if (!wh) {
        return WorkspaceLayoutMode::Default;
    }
    auto* const layoutManager = m_running && m_runtime ? m_runtime->layoutManager() : nullptr;
    const auto* const settings = layoutManager ? m_runtime->settings() : nullptr;
    const std::uint32_t position = m_compositor->workspacePosition(workspace);
    if (!settings || position == 0 || screenId.isEmpty()) {
        return wh->layoutMode;
    }
    using Mode = PhosphorZones::AssignmentEntry::Mode;
    const auto runs = [&](Mode mode) {
        return m_runtime->modeEnabled(mode)
            && !PhosphorEngineRuntime::isContextDisabled(settings, mode, screenId, static_cast<int>(position),
                                                         QString{});
    };
    switch (layoutManager->modeForScreen(screenId, static_cast<int>(position), QString{})) {
    case Mode::Scrolling:
        if (runs(Mode::Scrolling)) {
            return WorkspaceLayoutMode::Scroll;
        }
        break;
    case Mode::Autotile:
        if (algorithmFor(*layoutManager, screenId, position) == PhosphorZones::NoTilingAlgorithm) {
            // The user chose no layout. The engine keeps the zones of the windows for later, but it does not snap.
            return WorkspaceLayoutMode::Default;
        }
        if (runs(Mode::Autotile) && tilesContext(*layoutManager, *settings, screenId, position)) {
            return wh->layoutMode == WorkspaceLayoutMode::Luau ? WorkspaceLayoutMode::Luau
                                                               : WorkspaceLayoutMode::Autotile;
        }
        break;
    case Mode::Snapping:
        break;
    }
    // The engine snaps where the mode of the workspace is turned off, when the settings allow it there.
    return runs(Mode::Snapping) ? WorkspaceLayoutMode::Snap : WorkspaceLayoutMode::Default;
}

bool PlacementController::hasWorkspaceSettings(WorkspaceId workspace) const
{
    namespace ActionType = PhosphorEngineRules::ActionType;
    const WorkspaceHot* const wh = m_compositor ? m_compositor->workspaces().hot(workspace) : nullptr;
    const int desktop = wh ? static_cast<int>(m_compositor->workspacePosition(workspace)) : 0;
    if (desktop < 1) {
        return false;
    }
    // applyWorkspaceLayoutMode() writes the mode of the workspace as settings too, and those go with the workspace.
    const bool ownMode = wh->layoutMode != WorkspaceLayoutMode::Default;
    const bool ownDisable = wh->layoutMode == WorkspaceLayoutMode::Off;
    // "Off" on one part of an output goes with the workspace too.
    const auto isOffOnPart = [&](const PhosphorRules::Rule& rule) {
        QString screenId;
        int number = 0;
        QString activity;
        return PhosphorEngineRules::ContextRuleBridge::contextDimsOf(rule.match, screenId, number, activity)
            && isPartOff(workspace, screenId);
    };
    const auto written = [ownMode](bool ownDisable, const PhosphorRules::RuleAction& action) {
        return (ownDisable && action.type == ActionType::DisableEngine)
            || (ownMode
                && (action.type == ActionType::SetEngineMode || action.type == ActionType::SetSnappingLayout
                    || action.type == ActionType::SetTilingAlgorithm
                    || action.type == ActionType::SetScrollingTemplate));
    };
    const QList<PhosphorRules::Rule> rules = m_ruleSet.rules();
    return std::any_of(rules.cbegin(), rules.cend(), [&](const PhosphorRules::Rule& rule) {
        return PhosphorEngineRuntime::contextSettingDesktop(rule) == desktop
            && !std::all_of(rule.actions.cbegin(), rule.actions.cend(),
                            std::bind_front(written, ownDisable || isOffOnPart(rule)));
    });
}

QStringList PlacementController::availableLayoutModes() const
{
    QStringList modes;
    if (const auto* const registry = m_running && m_runtime ? m_runtime->modeRegistry() : nullptr) {
        for (const PhosphorEngine::PlacementModeDescriptor& desc : registry->descriptors()) {
            if (m_runtime->modeEnabledById(desc.id)) {
                modes.append(desc.id);
            }
        }
    }
    if (!modes.isEmpty()) {
        modes.append(QStringLiteral("off"));
    }
    return modes;
}

bool PlacementController::hasLoadedMode(const QString& modeId) const
{
    return m_running && m_runtime && m_runtime->modeRegistry() && m_runtime->modeRegistry()->contains(modeId);
}

QVariantList PlacementController::overviewModes() const
{
    QVariantList result;
    const auto* const registry = m_running && m_runtime ? m_runtime->modeRegistry() : nullptr;
    if (!registry) {
        return result;
    }
    const QList<PhosphorEngine::PlacementModeDescriptor> descriptors = registry->descriptors();
    result.reserve(descriptors.size());
    for (const PhosphorEngine::PlacementModeDescriptor& desc : descriptors) {
        QVariantList actions;
        bool hasEditLayout = false;
        for (const PhosphorEngine::PlacementModeOverviewAction& action : desc.overviewActions) {
            if (action.id == QLatin1String("edit-layout")) {
                hasEditLayout = true;
            }
            actions.append(QVariantMap{
                {QStringLiteral("id"), action.id},
                {QStringLiteral("icon"), action.icon},
                {QStringLiteral("label"), action.label},
            });
        }
        const bool supportsEditor = desc.id == PhosphorLayout::ModeId::Snapping
            || desc.layoutSupport == PhosphorEngine::LayoutSupport::Templates;
        if (supportsEditor && !hasEditLayout) {
            actions.append(QVariantMap{
                {QStringLiteral("id"), QStringLiteral("edit-layout")},
                {QStringLiteral("icon"), QStringLiteral("edit")},
                {QStringLiteral("label"), tr("Edit the layout")},
            });
        }
        result.append(QVariantMap{
            {QStringLiteral("id"), desc.id},
            {QStringLiteral("name"), desc.name},
            {QStringLiteral("icon"), desc.icon},
            {QStringLiteral("enabled"), m_runtime->modeEnabledById(desc.id)},
            {QStringLiteral("overviewActions"), actions},
        });
    }
    return result;
}

QString PlacementController::runningModeId(WorkspaceId workspace) const
{
    const WorkspaceHot* const wh = m_compositor ? m_compositor->workspaces().hot(workspace) : nullptr;
    if (!wh) {
        return {};
    }
    return runningModeId(workspace, wh->output.isValid() ? wh->output : m_compositor->primaryOutput());
}

QString PlacementController::runningModeId(WorkspaceId workspace, OutputId output) const
{
    return runningModeId(workspace, screenIdForOutput(output));
}

QString PlacementController::runningModeId(WorkspaceId workspace, const QString& screenId) const
{
    const WorkspaceHot* const wh = m_compositor ? m_compositor->workspaces().hot(workspace) : nullptr;
    if (!wh || !m_running || !m_runtime) {
        return {};
    }
    const auto* const registry = m_runtime->modeRegistry();
    if (!registry || registry->isEmpty()) {
        return {};
    }
    const auto* const layoutManager = m_runtime->layoutManager();
    const std::uint32_t position = m_compositor->workspacePosition(workspace);
    if (layoutManager && position > 0 && !screenId.isEmpty()) {
        const QString assignedModeId =
            layoutManager->assignmentEntryForScreen(screenId, static_cast<int>(position), QString{}).effectiveModeId();
        const bool isBuiltIn = assignedModeId == PhosphorLayout::ModeId::Snapping
            || assignedModeId == PhosphorLayout::ModeId::Autotile
            || assignedModeId == PhosphorLayout::ModeId::Scrolling;
        if (!assignedModeId.isEmpty() && !isBuiltIn && registry->contains(assignedModeId)
            && m_runtime->modeEnabledById(assignedModeId) && !isPartOff(workspace, screenId)
            && wh->layoutMode != WorkspaceLayoutMode::Off) {
            bool contextDisabled = false;
            if (const auto* const resolver = m_runtime->contextResolver()) {
                PhosphorContext::ContextHandle handle =
                    resolver->handleForPersisted(screenId, static_cast<int>(position), QString{});
                handle.setModeId(assignedModeId);
                contextDisabled = resolver->isDisabled(handle);
            }
            if (!contextDisabled) {
                return assignedModeId;
            }
        }
    }
    switch (runningLayoutMode(workspace, screenId)) {
    case WorkspaceLayoutMode::Snap:
        return registry->contains(QString(PhosphorLayout::ModeId::Snapping)) ? QString(PhosphorLayout::ModeId::Snapping)
                                                                             : QString();
    case WorkspaceLayoutMode::Autotile:
    case WorkspaceLayoutMode::Luau:
        return registry->contains(QString(PhosphorLayout::ModeId::Autotile)) ? QString(PhosphorLayout::ModeId::Autotile)
                                                                             : QString();
    case WorkspaceLayoutMode::Scroll:
        return registry->contains(QString(PhosphorLayout::ModeId::Scrolling))
            ? QString(PhosphorLayout::ModeId::Scrolling)
            : QString();
    case WorkspaceLayoutMode::Default:
    case WorkspaceLayoutMode::Off:
        break;
    }
    return {};
}

void PlacementController::setEngineFileReloadEnabled(bool enabled)
{
    m_engineFileReload = enabled;
    if (m_runtime) {
        m_runtime->setFileReloadEnabled(enabled);
    }
}

void PlacementController::setEngineFileMessagesHeld(bool held)
{
    m_engineFileMessagesHeld = held;
    if (m_runtime) {
        m_runtime->setFileMessagesHeld(held);
    }
}

void PlacementController::layOutHiddenZones(WorkspaceId workspace, const QStringList& screenIds, int desktop)
{
    auto* const snap = m_runtime->snapService();
    const auto* const layouts = m_runtime->layoutManager();
    if (screenIds.isEmpty() || !snap || !layouts) {
        return;
    }
    QList<PhosphorEngine::PlacementStateKey> contexts;
    for (const QString& screenId : screenIds) {
        contexts.append({.screenId = screenId, .desktop = desktop, .activity = {}});
    }
    const auto layoutFor = [&](const QString& screenId, int number) -> const PhosphorZones::Layout* {
        return runningLayoutMode(workspace, screenId) == WorkspaceLayoutMode::Snap
            ? layouts->layoutForScreen(screenId, number, QString{})
            : nullptr;
    };
    snap->layOutAfterTiling({}, PhosphorZones::LayoutUtils::buildGlobalZonePositionMap(layouts->layouts()), layoutFor,
                            contexts);
}

bool PlacementController::setWorkspacePlacementDisabled(const QStringList& screens, int desktop, bool disabled,
                                                        bool* isPartial)
{
    using Mode = PhosphorZones::AssignmentEntry::Mode;
    auto* const settings = m_runtime->settings();
    const auto* const layoutManager = m_runtime->layoutManager();
    if (!settings || !layoutManager) {
        return false;
    }
    if (!disabled) {
        return removeOffEntries(offEntriesOf(screens, desktop));
    }
    const QString suffix = QLatin1Char('/') + QString::number(desktop);
    bool written = false;
    // The engine has one list for each mode, and it moves the entries when a workspace gets a different number. The
    // list of the mode that the workspace has comes last, because it turns the placement on or off. Snapping comes
    // before it, because a workspace whose tiling is off can still snap.
    std::array modes{Mode::Snapping, Mode::Autotile, Mode::Scrolling};
    const Mode current = layoutManager->modeForScreen(screens.value(0), desktop, QString{});
    std::ranges::stable_sort(modes, {}, [current](Mode mode) {
        return mode == current ? 2 : mode == Mode::Snapping ? 1 : 0;
    });
    for (const Mode mode : modes) {
        QStringList entries = settings->disabledDesktops(mode);
        const QStringList before = entries;
        for (const QString& screenId : screens) {
            for (const QString& name : PhosphorScreens::ScreenIdentity::variantsFor(screenId)) {
                entries.removeAll(name + suffix);
            }
            entries.append(screenId + suffix);
        }
        if (entries != before) {
            if (!settings->setDisabledDesktops(mode, entries)) {
                if (isPartial) {
                    *isPartial = written;
                }
                return false;
            }
            written = true;
        }
    }
    return true;
}

bool PlacementController::runPlacementAction(const QString& action, OutputId output, const QString& part)
{
    if (!m_running || !m_runtime || !m_compositor) {
        return false;
    }
    const WorkspaceId activeWs = output.isValid() ? m_compositor->activeWorkspaceForOutput(output) : WorkspaceId{};
    const auto resolveTargetScreen = [&]() -> QString {
        if (!part.isEmpty() && partsOf(output).contains(part)) {
            return part;
        }
        if (activeWs.isValid()) {
            const QString inUse = partInUse(activeWs, output);
            if (!inUse.isEmpty()) {
                return inUse;
            }
        }
        return screenIdForOutput(output);
    };
    if (action == QLatin1String("edit-layout")) {
        auto* const layoutService = m_runtime->layoutService();
        const OutputHot* const oh = output.isValid() ? m_compositor->outputs().hot(output) : nullptr;
        if (!layoutService || !oh || !oh->enabled) {
            return false;
        }
        const QString screenId = resolveTargetScreen();
        if (screenId.isEmpty()) {
            return layoutService->openEditor();
        }
        const auto* const layoutManager = m_runtime->layoutManager();
        const int desktop = activeWs.isValid() ? static_cast<int>(m_compositor->workspacePosition(activeWs)) : 0;
        const QString activeModeId = activeWs.isValid() ? runningModeId(activeWs, screenId) : QString();
        if (activeModeId == PhosphorLayout::ModeId::Scrolling) {
            if (layoutManager && desktop > 0) {
                const PhosphorZones::ScrollingTemplate templ =
                    layoutManager->scrollingTemplateForContext(screenId, desktop, {});
                if (templ.isValid()) {
                    return layoutService->openEditorForScrollingTemplate(templ.id.toString());
                }
            }
            return layoutService->openEditorForScrollingTemplate(QString());
        }
        if (activeModeId == PhosphorLayout::ModeId::Snapping && layoutManager) {
            const PhosphorZones::Layout* const layout = desktop > 0
                ? layoutManager->layoutForScreen(screenId, desktop, {})
                : layoutManager->resolveLayoutForScreen(screenId);
            if (layout) {
                return layoutService->openEditorForLayoutOnScreen(layout->id().toString(), screenId);
            }
        }
        return layoutService->openEditorForScreen(screenId);
    }
    const QString screenId = resolveTargetScreen();
    const QString activeModeId = activeWs.isValid() ? runningModeId(activeWs, screenId) : QString();

    const bool isBuiltInAction = (action == QLatin1String("snap-all")
                                  && (activeModeId.isEmpty() || activeModeId == PhosphorLayout::ModeId::Snapping))
        || (action == QLatin1String("promote")
            && (activeModeId.isEmpty() || activeModeId == PhosphorLayout::ModeId::Autotile))
        || ((action == QLatin1String("expand-column") || action == QLatin1String("equalize-columns"))
            && (activeModeId.isEmpty() || activeModeId == PhosphorLayout::ModeId::Scrolling))
        || (action == QLatin1String("retile")
            && (activeModeId.isEmpty() || activeModeId == PhosphorLayout::ModeId::Autotile
                || activeModeId == PhosphorLayout::ModeId::Scrolling));

    if (!isBuiltInAction) {
        if (screenId.isEmpty() || activeModeId.isEmpty()) {
            return false;
        }
        PhosphorEngine::PlacementEngineBase* const eng = m_runtime->engine(activeModeId);
        if (!eng || !eng->isMasterEnabled()) {
            return false;
        }
        const QVariantMap result = eng->invokeModeAction(action, {{QStringLiteral("screenId"), screenId}});
        return result.value(QStringLiteral("handled")).toBool();
    }

    auto* const shortcuts = m_runtime->shortcutManager();
    if (!shortcuts) {
        return false;
    }
    // The engine takes the screen of the focused window, which can be on another output.
    ViewId target;
    const bool promotes = action == QLatin1String("promote");
    const auto here = [this, output, promotes](ViewId id) {
        const ViewHot* const vh = m_compositor->views().hot(id);
        // Only a window with a tile can be the main one.
        return vh && vh->output == output && m_compositor->isViewVisibleOnActiveWorkspace(id)
            && !(promotes && vh->floating);
    };
    if (here(m_compositor->activeView())) {
        target = m_compositor->activeView();
    } else if (const ViewId tiled = tiledWindowFor(m_compositor->activeView()); here(tiled)) {
        target = tiled;
    } else {
        const auto& order = m_compositor->raiseOrder();
        const auto it = std::find_if(order.rbegin(), order.rend(), here);
        if (it == order.rend()) {
            return false;
        }
        target = *it;
        m_compositor->focusView(target);
    }
    if (action == QLatin1String("snap-all")) {
        Q_EMIT shortcuts->snapAllWindowsRequested();
    } else if (action == QLatin1String("retile")) {
        Q_EMIT shortcuts->retileRequested();
    } else if (action == QLatin1String("expand-column")) {
        Q_EMIT shortcuts->scrollExpandColumnRequested();
    } else if (action == QLatin1String("equalize-columns")) {
        Q_EMIT shortcuts->scrollEqualizeColumnWidthsRequested();
    } else if (promotes) {
        auto* const tiles = m_runtime->autotileService();
        if (!tiles) {
            return false;
        }
        tiles->promoteToMaster(engineWindowIdForView(target));
    } else {
        return false;
    }
    return true;
}

StripId PlacementController::stripOf(OutputId output, const QString& screenId)
{
    return {.output = output,
            .part = static_cast<std::uint32_t>(PhosphorIdentity::VirtualScreenId::extractIndex(screenId) + 1)};
}

void PlacementController::forgetStrips(OutputId output)
{
    if (m_gesturePanActive && output == m_gestureOutput) {
        cancelActiveTouchpadGesture();
    }
    if (m_motionRuntime) {
        m_motionRuntime->forgetStripOutput(output);
    }
}

void PlacementController::forgetStripsOfMovedParts(OutputId output)
{
    if (!m_motionRuntime) {
        return;
    }
    for (const QString& part : partsOf(output)) {
        const StripId strip = stripOf(output, part);
        const std::optional<RectI> area = m_motionRuntime->movingStripPart(strip);
        if (!area || *area == partArea(part)) {
            continue;
        }
        if (m_gesturePanActive && strip == stripOf(m_gestureOutput, m_gestureScreenId)) {
            cancelActiveTouchpadGesture();
        }
        m_motionRuntime->forgetStrip(strip);
    }
}

RectI PlacementController::partArea(const QString& screenId) const
{
    const auto* const screens = m_runtime ? m_runtime->screenManager() : nullptr;
    if (!screens || !PhosphorIdentity::VirtualScreenId::isVirtual(screenId)) {
        return {};
    }
    const QRect part = screens->screenGeometry(screenId);
    return {part.x(), part.y(), part.width(), part.height()};
}

QStringList PlacementController::partsOf(OutputId output) const
{
    const auto* const screens = m_runtime ? m_runtime->screenManager() : nullptr;
    const QString screenId = screens ? screenIdForOutput(output) : QString();
    return !screenId.isEmpty() && screens->hasVirtualScreens(screenId) ? screens->virtualScreenIdsFor(screenId)
                                                                       : QStringList{};
}

QString PlacementController::partInUse(WorkspaceId workspace, OutputId output) const
{
    const QStringList parts = partsOf(output);
    if (parts.isEmpty()) {
        return {};
    }
    const QString screenId = screenIdForOutput(output);
    QString part;
    const ViewId active = m_compositor->activeView();
    if (const ViewHot* const vh = m_compositor->views().hot(active);
        vh && vh->output == output && (vh->workspace == workspace || vh->sticky)) {
        part = engineScreenFor(active, screenId);
    } else if (outputAtCursor(*m_compositor) == output) {
        const QPoint pointer(static_cast<int>(std::floor(m_compositor->input().pointerX())),
                             static_cast<int>(std::floor(m_compositor->input().pointerY())));
        part = m_runtime->screenManager()->virtualScreenAt(pointer, screenId);
    }
    return parts.contains(part) ? part : parts.first();
}

QStringList PlacementController::windowIdsWithoutPlaceInView() const
{
    QStringList ids;
    const auto* const registry = m_running && m_runtime ? m_runtime->windowRegistry() : nullptr;
    if (!registry) {
        return ids;
    }
    if (!m_minimizedViews.isEmpty()) {
        for (const QStringList instances = registry->instanceIds(); const QString& instance : instances) {
            const QString id = registry->canonicalizeForLookup(instance);
            if (registry->minimizedState(id).value_or(false)) {
                ids.append(id);
            }
        }
    }
    if (m_refusedFloats.isEmpty()) {
        return ids;
    }
    // handleWorkspaceChanged() reports the refused floats in the order of this set.
    for (const std::uint64_t raw : m_liveViews) {
        const ViewId view{raw};
        const ViewHot* const vh = isRefusedFloat(view) ? m_compositor->views().hot(view) : nullptr;
        if (vh && vh->floating && !vh->floatsWithoutChoice) {
            if (const QString id = engineWindowIdForView(view); !ids.contains(id)) {
                ids.append(id);
            }
        }
    }
    return ids;
}

void PlacementController::collectOverviewStrips(OutputId output, std::vector<OverviewStrip>& out) const
{
    if (!m_running || !m_runtime || !m_runtime->scrollEngine() || !partsOf(output).isEmpty()) {
        return;
    }
    const QString screenId = screenIdForOutput(output);
    const QStringList leftOut = windowIdsWithoutPlaceInView();
    for (const WorkspaceId workspace : m_compositor->workspacesForOutput(output)) {
        if (runningLayoutMode(workspace, screenId) != WorkspaceLayoutMode::Scroll) {
            continue;
        }
        OverviewStrip strip{.output = output,
                            .workspace = workspace,
                            .places = {},
                            .vertical = scrollAxisVerticalForScreen(screenId)};
        collectStripPlaces(screenId, workspace, leftOut, strip.places);
        out.push_back(std::move(strip));
    }
}

void PlacementController::collectStripPlaces(const QString& screenId, WorkspaceId workspace, const QStringList& leftOut,
                                             std::vector<OverviewStripPlace>& out) const
{
    const auto* const engine =
        m_runtime ? qobject_cast<PhosphorEngine::ScrollEngineBase*>(m_runtime->scrollEngine()) : nullptr;
    if (!engine) {
        return;
    }
    const int desktop = static_cast<int>(m_compositor->workspacePosition(workspace));
    for (const auto& tile : engine->stripTilesForDesktop(screenId, desktop, leftOut)) {
        // The engine knows a tab group as one window, and only the tab that shows is drawn.
        const ViewId view = m_compositor->shownTabFor(resolveViewByWindowId(tile.windowId));
        if (!tile.hidden && view.isValid()) {
            out.push_back(
                {.view = view, .x = tile.rect.x(), .y = tile.rect.y(), .overflows = tile.overflows, .area = {}});
        }
    }
}

void PlacementController::collectOverviewZones(OutputId output, std::vector<OverviewZones>& out) const
{
    auto* const layouts = m_running && m_runtime ? m_runtime->layoutManager() : nullptr;
    const auto* const tracker = layouts && m_runtime->windowTracker() ? m_runtime->windowTracker()->service() : nullptr;
    if (!tracker) {
        return;
    }
    const QStringList parts = partsOf(output);
    const QStringList screenIds = parts.isEmpty() ? QStringList{screenIdForOutput(output)} : parts;
    const QStringList leftOut = windowIdsWithoutPlaceInView();
    for (const WorkspaceId workspace : m_compositor->workspacesForOutput(output)) {
        OverviewZones snapping{.output = output, .workspace = workspace, .zones = {}, .loose = {}};
        const int desktop = static_cast<int>(m_compositor->workspacePosition(workspace));
        bool snaps = false;
        for (const QString& screenId : screenIds) {
            if (cachedLayoutMode(workspace, screenId) != WorkspaceLayoutMode::Snap) {
                continue;
            }
            snaps = true;
            auto* const layout = layouts->layoutForScreen(screenId, desktop, QString{});
            if (!layout) {
                continue;
            }
            const QSet<QUuid> used = tracker->buildOccupiedZoneSetWithout(leftOut, screenId, desktop);
            for (PhosphorZones::Zone* const zone : layout->zones()) {
                const QRect rect = PhosphorEngineRuntime::GeometryUtils::getZoneGeometryForScreen(
                    m_runtime->screenManager(), zone, nullptr, screenId, layout, m_runtime->settings(), layouts);
                if (rect.isValid()) {
                    snapping.zones.push_back({.id = zone->id().toString().toStdString(),
                                              .screen = screenId.toStdString(),
                                              .frame = RectI{rect.x(), rect.y(), rect.width(), rect.height()},
                                              .number = zone->zoneNumber(),
                                              .occupied = used.contains(zone->id())});
                }
            }
        }
        if (!snaps) {
            continue;
        }
        std::vector<OverviewWindow> windows;
        std::vector<OverviewWindow> cards;
        m_compositor->overviewWindows(output, workspace, windows, &cards);
        for (const auto* const list : {&windows, &cards}) {
            for (const OverviewWindow& window : *list) {
                // Another part of the output can tile its windows.
                const EnginePlace place = enginePlaceFor(window.view, workspace);
                const ViewHot* const vh = m_compositor->views().hot(window.view);
                if (place.mode == WorkspaceLayoutMode::Snap && vh && (vh->floating || !place.isHeld)) {
                    snapping.loose.push_back(window.view);
                }
            }
        }
        std::ranges::sort(snapping.loose, {}, &ViewId::raw);
        out.push_back(std::move(snapping));
    }
}

bool PlacementController::isInZone(ViewId view, const OverviewZone& zone) const
{
    const auto* const windows = m_running && m_runtime ? m_runtime->windowTracker() : nullptr;
    if (!windows || !isPlacedByZone(view)) {
        return false;
    }
    // Two outputs with the same layout have the same zone ids.
    const QString window = engineWindowIdForView(view);
    return windows->service()->screenForWindow(window) == QString::fromStdString(zone.screen)
        && windows->service()->zonesForWindow(window).contains(QString::fromStdString(zone.id));
}

QString PlacementController::partName(OutputId output, const QString& part) const
{
    const auto* const screens = m_running && m_runtime ? m_runtime->screenManager() : nullptr;
    if (!screens) {
        return {};
    }
    const auto parts = screens->virtualScreenConfig(screenIdForOutput(output)).screens;
    const auto it = std::ranges::find(parts, part, &PhosphorScreens::VirtualScreenDef::id);
    if (it == parts.cend()) {
        return {};
    }
    // The settings store a number as the name of a part that the user gave no name.
    if (const QString name = it->displayName.simplified();
        !name.isEmpty() && name != QStringLiteral("Screen %1").arg(it->index + 1)) {
        return name;
    }
    const auto translated = [](const char* text) {
        return QCoreApplication::translate("OutputPart", text);
    };
    const bool isRow = std::ranges::all_of(parts, [](const auto& def) {
        const auto edges = def.physicalEdges();
        return edges.top && edges.bottom;
    });
    const bool isColumn = std::ranges::all_of(parts, [](const auto& def) {
        const auto edges = def.physicalEdges();
        return edges.left && edges.right;
    });
    const auto edges = it->physicalEdges();
    if (parts.size() <= 3 && isRow != isColumn) {
        if (isRow) {
            return edges.left ? translated(QT_TRANSLATE_NOOP("OutputPart", "left part"))
                : edges.right ? translated(QT_TRANSLATE_NOOP("OutputPart", "right part"))
                              : translated(QT_TRANSLATE_NOOP("OutputPart", "middle part"));
        }
        return edges.top   ? translated(QT_TRANSLATE_NOOP("OutputPart", "top part"))
            : edges.bottom ? translated(QT_TRANSLATE_NOOP("OutputPart", "bottom part"))
                           : translated(QT_TRANSLATE_NOOP("OutputPart", "middle part"));
    }
    return translated(QT_TRANSLATE_NOOP("OutputPart", "part %1")).arg(it->index + 1);
}

void PlacementController::putInZone(ViewId view, OutputId output, WorkspaceId workspace, const OverviewZone& zone)
{
    auto* const snap = m_running && m_runtime ? m_runtime->snapService() : nullptr;
    const auto* const tracker = snap && m_runtime->windowTracker() ? m_runtime->windowTracker()->service() : nullptr;
    const QString windowId = engineWindowIdForView(view);
    const ViewHot* const vh = m_compositor->views().hot(view);
    // A dialog floats always, so it cannot have a zone.
    if (!tracker || windowId.isEmpty() || !vh || m_compositor->isEffectiveDialog(vh->toplevel)) {
        return;
    }
    const QString zoneId = QString::fromStdString(zone.id);
    const QString screenId = QString::fromStdString(zone.screen);
    const auto holds = [&](const QString& window, const QString& heldZone, const QString& screen) {
        return tracker->screenForWindow(window) == screen && tracker->zonesForWindow(window).contains(heldZone);
    };
    if (isInZone(view, zone)) {
        cancelPendingOutputMove(view, /*markTouched=*/true, /*deferCrossingFromPreMove=*/false, /*clearDeferred=*/true);
        return;
    }
    const QStringList oldZones = isPlacedByZone(view) ? tracker->zonesForWindow(windowId) : QStringList();
    const QString oldScreen = tracker->screenForWindow(windowId);
    // The engine works on the workspace that the output shows, when snapping does not run there. A swap needs that for
    // both places.
    const WorkspaceId active = m_compositor->activeWorkspaceForOutput(output);
    const auto snapsNow = [&](const QString& screen) {
        return runningLayoutMode(active, screen) == WorkspaceLayoutMode::Snap;
    };
    const bool activates = active != workspace && !(snapsNow(screenId) && (oldZones.isEmpty() || snapsNow(oldScreen)));
    if (activates && !m_compositor->activateWorkspace(workspace, output)) {
        return;
    }
    // The windows in the zone go to the place of the other one. The first one shows.
    std::vector<OverviewWindow> windows;
    m_compositor->overviewWindows(output, workspace, windows);
    QStringList others;
    for (auto it = windows.rbegin(); it != windows.rend(); ++it) {
        if (isInZone(it->view, zone)) {
            others.append(engineWindowIdForView(it->view));
        }
    }
    if (!others.isEmpty() && !oldZones.isEmpty()) {
        snap->swapWindowsById(windowId, others.takeFirst());
    } else {
        snap->moveWindowToZoneOnScreen(windowId, zoneId, screenId);
    }
    // A rule or a small size can keep a window out of a zone, and then each window keeps its place.
    if (!holds(windowId, zoneId, screenId)) {
        if (activates) {
            (void)m_compositor->activateWorkspace(active, output);
        }
        return;
    }
    // The engine puts a window on the shown workspace when it gets no number.
    const int desktop =
        active == workspace || activates ? 0 : static_cast<int>(m_compositor->workspacePosition(workspace));
    for (const QString& other : std::as_const(others)) {
        if (oldZones.isEmpty()) {
            snap->setWindowFloat(other, true);
            continue;
        }
        snap->moveWindowToZoneOnScreen(other, oldZones.first(), oldScreen);
        auto* const engine = m_runtime->windowTracker()->snapEngine();
        if (oldZones.size() > 1 && engine && !holds(other, zoneId, screenId)
            && holds(other, oldZones.first(), oldScreen)) {
            engine->commitUserSnap(other, oldZones, oldScreen, tracker->resolveZoneGeometry(oldZones, oldScreen), {},
                                   desktop);
        }
    }
}

bool PlacementController::isPartOff(WorkspaceId workspace, const QString& part) const
{
    using Mode = PhosphorZones::AssignmentEntry::Mode;
    const auto* const settings = m_runtime ? m_runtime->settings() : nullptr;
    const int desktop = settings && m_compositor ? static_cast<int>(m_compositor->workspacePosition(workspace)) : 0;
    return desktop > 0 && PhosphorIdentity::VirtualScreenId::isVirtual(part)
        && std::ranges::all_of(std::array{Mode::Snapping, Mode::Autotile, Mode::Scrolling}, [&](Mode mode) {
               return settings->isDesktopDisabled(mode, part, desktop);
           });
}

QVariantList PlacementController::describeParts(WorkspaceId workspace) const
{
    QVariantList described;
    const WorkspaceHot* const wh = m_running && m_compositor ? m_compositor->workspaces().hot(workspace) : nullptr;
    if (!wh) {
        return described;
    }
    const bool isPerOutput = m_compositor->workspaceSwitchMode() == WorkspaceSwitchMode::PerOutput;
    for (const OutputId oid : m_compositor->outputs().ids()) {
        const OutputHot* const oh = m_compositor->outputs().hot(oid);
        if (!oh || !oh->enabled || (isPerOutput && wh->output.isValid() && wh->output != oid)) {
            continue;
        }
        for (const QString& part : partsOf(oid)) {
            const bool isOff = wh->layoutMode == WorkspaceLayoutMode::Off || isPartOff(workspace, part);
            QString modeName;
            if (!isOff) {
                const QString activeModeId = runningModeId(workspace, part);
                const bool isBuiltIn = activeModeId == PhosphorLayout::ModeId::Snapping
                    || activeModeId == PhosphorLayout::ModeId::Autotile
                    || activeModeId == PhosphorLayout::ModeId::Scrolling;
                if (!activeModeId.isEmpty() && !isBuiltIn) {
                    modeName = activeModeId;
                }
            }
            if (modeName.isEmpty()) {
                const std::string_view mode =
                    workspaceLayoutModeName(isOff ? WorkspaceLayoutMode::Off : runningLayoutMode(workspace, part));
                modeName = QString::fromUtf8(mode.data(), static_cast<qsizetype>(mode.size()));
            }
            described.append(QVariantMap{{QStringLiteral("id"), part}, {QStringLiteral("layoutMode"), modeName}});
        }
    }
    return described;
}

std::vector<OutputId> PlacementController::outputsOfWorkspace(WorkspaceId workspace) const
{
    std::vector<OutputId> outputs;
    const WorkspaceHot* const wh = m_compositor->workspaces().hot(workspace);
    const bool isOnOne =
        wh && wh->output.isValid() && m_compositor->workspaceSwitchMode() == WorkspaceSwitchMode::PerOutput;
    for (const OutputId oid : m_compositor->outputs().ids()) {
        const OutputHot* const oh = m_compositor->outputs().hot(oid);
        if (wh && oh && oh->enabled && (!isOnOne || wh->output == oid)) {
            outputs.push_back(oid);
        }
    }
    return outputs;
}

QString PlacementController::requestedAlgorithm(WorkspaceId workspace) const
{
    const WorkspaceCold* const wc = m_compositor->workspaces().cold(workspace);
    if (!wc || wc->layoutScriptId.empty()
        || m_compositor->workspaceLayoutMode(workspace) != WorkspaceLayoutMode::Autotile) {
        return {};
    }
    const QString candidate = utf8ToQString(wc->layoutScriptId);
    auto* const tiling = m_runtime->autotileService();
    return tiling && tiling->availableAlgorithms().contains(candidate) ? candidate : QString();
}

void PlacementController::noteUnsavedMode(WorkspaceId workspace, const QStringList& screenIds)
{
    m_unsavedModeWorkspaces[workspace.raw].append(screenIds);
}

bool PlacementController::setPartOff(WorkspaceId workspace, const QString& part, bool off)
{
    const int desktop = static_cast<int>(m_compositor->workspacePosition(workspace));
    auto* const layoutManager = m_runtime->layoutManager();
    if (desktop < 1 || !layoutManager) {
        return false;
    }
    // The user can have repaired the file, and the lists start from its entries.
    layoutManager->rereadRulesAfterFailure();
    bool isPartial = false;
    if (!setWorkspacePlacementDisabled({part}, desktop, off, &isPartial)) {
        if (isPartial) {
            // The next choice of a mode puts the lists right.
            noteUnsavedMode(workspace, {part});
        }
        qCWarning(lcPhosphorPlacement) << "The engine cannot save the layout mode of workspace" << desktop << "on"
                                       << part;
        return false;
    }
    // The lists are right for this part again, so a later choice for another part leaves it alone.
    if (const auto unsaved = m_unsavedModeWorkspaces.find(workspace.raw); unsaved != m_unsavedModeWorkspaces.end()) {
        unsaved->second.removeAll(part);
    }
    if (off) {
        m_usedWorkspaces.insert(workspace.raw);
    } else {
        QSet<QString> shown;
        layOutAfterOff(workspace, {part}, shown);
        if (auto* const layouts = m_runtime->layoutService(); layouts && !shown.isEmpty()) {
            layouts->applyAssignmentChangesFor(
                shown, /*announcesMissingLayout=*/!(m_isTilingChoice && lacksAlgorithm(workspace, part)));
        }
    }
    return true;
}

void PlacementController::layOutAfterOff(WorkspaceId workspace, const QStringList& screenIds, QSet<QString>& shown)
{
    QStringList hidden;
    for (const QString& screenId : screenIds) {
        const OutputId output = outputIdForScreenId(screenId);
        if (!PhosphorIdentity::VirtualScreenId::isVirtual(screenId) && !partsOf(output).isEmpty()) {
            continue; // The engine lays out the parts of a split output, and not the output.
        }
        if (PhosphorIdentity::VirtualScreenId::isVirtual(screenId) && output.isValid()
            && !partsOf(output).contains(screenId)) {
            continue; // A part of an earlier split
        }
        if (output.isValid() && m_compositor->activeWorkspaceForOutput(output) == workspace) {
            shown.insert(screenId);
        } else {
            hidden.append(screenId);
        }
    }
    layOutHiddenZones(workspace, hidden, static_cast<int>(m_compositor->workspacePosition(workspace)));
}

bool PlacementController::chooseOnPlace(WorkspaceId workspace, const QString& place,
                                        const std::function<bool()>& choose)
{
    // A workspace can show on each output, so the mode can apply to the parts of the other outputs too.
    QStringList kept;
    for (const OutputId oid : m_compositor->outputs().ids()) {
        kept.append(partsOf(oid));
    }
    // A part can also be off because the engine did not save the end of "off". This choice repairs it.
    const auto unsaved = m_unsavedModeWorkspaces.find(workspace.raw);
    const QStringList repaired = unsaved == m_unsavedModeWorkspaces.end() ? QStringList{} : unsaved->second;
    kept.removeIf([&](const QString& other) {
        return other == place || repaired.contains(other) || !isPartOff(workspace, other);
    });
    const QScopedValueRollback<QStringList> guard(m_partsKeptOff, kept);
    const QScopedValueRollback<QString> chosen(m_chosenPlace, place);
    return choose();
}

static WorkspaceLayoutMode workspaceModeOf(PhosphorZones::AssignmentEntry::Mode mode)
{
    switch (mode) {
    case PhosphorZones::AssignmentEntry::Snapping:
        return WorkspaceLayoutMode::Snap;
    case PhosphorZones::AssignmentEntry::Autotile:
        return WorkspaceLayoutMode::Autotile;
    case PhosphorZones::AssignmentEntry::Scrolling:
        return WorkspaceLayoutMode::Scroll;
    }
    return WorkspaceLayoutMode::Default;
}

bool PlacementController::isLayoutModeEnabled(WorkspaceLayoutMode mode) const
{
    const auto engineMode = engineModeOf(mode);
    if (!m_running || !m_runtime || !engineMode) {
        return true;
    }
    return m_runtime->modeEnabled(*engineMode);
}

std::optional<PlacementController::LayoutModeFault>
PlacementController::layoutModeFault(WorkspaceId workspace, const QString& screenId, WorkspaceLayoutMode mode) const
{
    const auto engineMode = engineModeOf(mode);
    const auto* const layouts = m_runtime->layoutManager();
    const auto* const service = m_runtime->layoutService();
    const int desktop = static_cast<int>(m_compositor->workspacePosition(workspace));
    if (!engineMode || !layouts || !service || desktop < 1 || screenId.isEmpty()) {
        return std::nullopt;
    }
    if (!isLayoutModeEnabled(mode)) {
        return LayoutModeFault::ModeOff;
    }
    if (const auto fault = service->widerOffEntry(*engineMode, screenId, {})) {
        return fault;
    }
    const QString output = PhosphorIdentity::VirtualScreenId::extractPhysicalId(screenId);
    // The mode of a workspace is an assignment of the output. A part with a mode of its own does not use it.
    PhosphorZones::LayoutRegistry::AssignmentUpdate update{
        .screenId = output,
        .virtualDesktop = desktop,
        .activity = {},
        .entry = layouts->assignmentWriteSeed(output, desktop, QString{})};
    update.entry.setModeId(PhosphorZones::AssignmentEntry::wireStringForMode(*engineMode));
    return layouts->modeAfterSaving(update, screenId, {}) == *engineMode ? std::nullopt
                                                                         : std::optional(LayoutModeFault::ModeRule);
}

static QString layoutModeFaultTextForName(PlacementController::LayoutModeFault fault, const QString& displayName)
{
    const auto translated = [](const char* text) {
        return QCoreApplication::translate("LayoutModeKey", text);
    };
    switch (fault) {
    case PlacementController::LayoutModeFault::ModeOff:
        return translated(QT_TRANSLATE_NOOP("LayoutModeKey", "%1 is off in the settings")).arg(displayName);
    case PlacementController::LayoutModeFault::ScreenOff:
    case PlacementController::LayoutModeFault::ActivityOff: // There are no activities here.
        return translated(QT_TRANSLATE_NOOP("LayoutModeKey", "%1 is off for this screen")).arg(displayName);
    case PlacementController::LayoutModeFault::ModeRule:
        return translated(QT_TRANSLATE_NOOP("LayoutModeKey", "A rule sets the mode"));
    case PlacementController::LayoutModeFault::NotSaved:
    case PlacementController::LayoutModeFault::WrongValue:
        return translated(QT_TRANSLATE_NOOP("LayoutModeKey", "Could not save the mode"));
    case PlacementController::LayoutModeFault::NoLayout:
        return translated(QT_TRANSLATE_NOOP("LayoutModeKey", "No layout for this mode"));
    }
    return {};
}

QString PlacementController::layoutModeFaultText(LayoutModeFault fault, WorkspaceLayoutMode mode)
{
    const auto translated = [](const char* text) {
        return QCoreApplication::translate("LayoutModeKey", text);
    };
    QString displayName;
    switch (engineModeOf(mode).value_or(PhosphorZones::AssignmentEntry::Snapping)) {
    case PhosphorZones::AssignmentEntry::Snapping:
        displayName = translated(QT_TRANSLATE_NOOP("LayoutModeKey", "Snapping"));
        break;
    case PhosphorZones::AssignmentEntry::Autotile:
        displayName = translated(QT_TRANSLATE_NOOP("LayoutModeKey", "Tiling"));
        break;
    case PhosphorZones::AssignmentEntry::Scrolling:
        displayName = translated(QT_TRANSLATE_NOOP("LayoutModeKey", "Scrolling"));
        break;
    }
    return layoutModeFaultTextForName(fault, displayName);
}

QString PlacementController::layoutModeFaultTextForModeId(LayoutModeFault fault, const QString& modeId) const
{
    if (modeId == PhosphorLayout::ModeId::Snapping) {
        return layoutModeFaultText(fault, WorkspaceLayoutMode::Snap);
    }
    if (modeId == PhosphorLayout::ModeId::Autotile || modeId == QLatin1String("tiling")) {
        return layoutModeFaultText(fault, WorkspaceLayoutMode::Autotile);
    }
    if (modeId == PhosphorLayout::ModeId::Scrolling) {
        return layoutModeFaultText(fault, WorkspaceLayoutMode::Scroll);
    }
    QString displayName = modeId;
    if (m_runtime && m_runtime->modeRegistry()) {
        if (const auto desc = m_runtime->modeRegistry()->descriptor(modeId)) {
            displayName = desc->name;
        }
    }
    return layoutModeFaultTextForName(fault, displayName);
}

void PlacementController::showLayoutModeFault(LayoutModeFault fault, WorkspaceLayoutMode mode, OutputId output)
{
    const OutputCold* const cold = m_compositor->outputs().cold(output);
    if (m_shellMessage) {
        m_shellMessage->show(QStringLiteral("info"), layoutModeFaultText(fault, mode),
                             cold ? utf8ToQString(cold->name) : QString());
    }
}

bool PlacementController::lacksAlgorithm(WorkspaceId workspace, const QString& screenId) const
{
    const auto* const layouts = m_runtime->layoutManager();
    const auto* const settings = m_runtime->settings();
    const std::uint32_t position = m_compositor->workspacePosition(workspace);
    constexpr auto kTiling = PhosphorZones::AssignmentEntry::Autotile;
    // Where tiling is off, that is the reason, and the engine tells it.
    return layouts && settings && position > 0
        && layouts->modeForScreen(screenId, static_cast<int>(position), {}) == kTiling
        && !layoutModeFault(workspace, screenId, WorkspaceLayoutMode::Autotile)
        && !settings->isDesktopDisabled(kTiling, screenId, static_cast<int>(position))
        && !tilesContext(*layouts, *settings, screenId, position);
}

void PlacementController::showModeInEffectOff(WorkspaceId workspace, const QString& place, OutputId output)
{
    const auto* const layouts = m_runtime->layoutManager();
    const auto* const settings = m_runtime->settings();
    const auto* const service = m_runtime->layoutService();
    const int desktop = static_cast<int>(m_compositor->workspacePosition(workspace));
    if (!layouts || !settings || !service || desktop < 1 || place.isEmpty()) {
        return;
    }
    const auto mode = layouts->modeForScreen(place, desktop, {});
    const WorkspaceLayoutMode shown = workspaceModeOf(mode);
    // As in the engine, a place that nothing gives a mode did not ask for snapping.
    const bool isAssigned =
        layouts->assignmentSource(place, desktop, {}) != PhosphorZones::LayoutRegistry::AssignmentSource::Default
        || layouts->assignsMode(place, desktop, {});
    const bool asksForMode = mode != PhosphorZones::AssignmentEntry::Snapping
        || (isAssigned && layouts->snappingLayoutForScreen(place, desktop, {}) != PhosphorZones::NoSnappingLayout);
    if (asksForMode && !isLayoutModeEnabled(shown)) {
        showLayoutModeFault(LayoutModeFault::ModeOff, shown, output);
    } else if (service->widerOffEntry(mode, place, {}) || settings->isDesktopDisabled(mode, place, desktop)) {
        showLayoutModeFault(LayoutModeFault::ScreenOff, shown, output);
    }
}

std::optional<OutputId> PlacementController::outputWithoutAlgorithm(WorkspaceId workspace, OutputId first) const
{
    std::vector<OutputId> outputs = outputsOfWorkspace(workspace);
    std::ranges::stable_partition(outputs, [&](OutputId output) {
        return output == first;
    });
    const auto found = std::ranges::find_if(outputs, [&](OutputId output) {
        const QStringList parts = partsOf(output);
        return std::ranges::any_of(parts.isEmpty() ? QStringList{screenIdForOutput(output)} : parts,
                                   [&](const QString& place) {
                                       return lacksAlgorithm(workspace, place);
                                   });
    });
    return found == outputs.end() ? std::nullopt : std::optional(*found);
}

PlacementController::NextLayoutMode PlacementController::nextLayoutModeOn(WorkspaceId workspace,
                                                                          const QString& place) const
{
    const WorkspaceLayoutMode stored = m_compositor->workspaceLayoutMode(workspace);
    const WorkspaceLayoutMode first = Compositor::layoutModeAfter(stored);
    const auto firstFault = layoutModeFault(workspace, place, first);
    NextLayoutMode next{first, firstFault};
    while (next.fault == LayoutModeFault::ModeOff || next.fault == LayoutModeFault::ScreenOff) {
        next.mode = Compositor::layoutModeAfter(next.mode);
        if (next.mode == first) {
            return {first, firstFault};
        }
        next.fault = layoutModeFault(workspace, place, next.mode);
    }
    // A workspace that is off comes back with the mode that a rule sets.
    if (stored == WorkspaceLayoutMode::Off && next.fault == LayoutModeFault::ModeRule) {
        const int number = static_cast<int>(m_compositor->workspacePosition(workspace));
        const WorkspaceLayoutMode ruled = workspaceModeOf(m_runtime->layoutManager()->modeForScreen(place, number, {}));
        if (!layoutModeFault(workspace, place, ruled)) {
            return {ruled, std::nullopt};
        }
    }
    // No other mode is on. The key then tells why, and it writes nothing when the place has its mode.
    const auto engineMode = engineModeOf(next.mode);
    const int desktop = static_cast<int>(m_compositor->workspacePosition(workspace));
    if (!next.fault && firstFault && engineMode
        && (stored == WorkspaceLayoutMode::Default || engineMode == engineModeOf(stored))
        && !m_unsavedModeWorkspaces.contains(workspace.raw)
        && !m_runtime->settings()->isDesktopDisabled(*engineMode, place, desktop)
        && m_runtime->layoutManager()->modeForScreen(place, desktop, {}) == *engineMode) {
        return {first, firstFault};
    }
    return next;
}

LayoutModeKeyResult PlacementController::handleLayoutModeKey(WorkspaceId workspace, OutputId output,
                                                             const WorkspaceLayoutMode* mode, std::string_view scriptId)
{
    if (!m_running || !m_compositor || !m_runtime) {
        return LayoutModeKeyResult::NotRunning;
    }
    if (auto* const layouts = m_runtime->layoutManager()) {
        // The user can have repaired the file, and the checks below read its entries.
        layouts->rereadRulesAfterFailure();
    }
    const WorkspaceLayoutMode stored = m_compositor->workspaceLayoutMode(workspace);
    // All that a choice of a mode can change. A rule can win over the choice on another output, so the screens that the
    // engine lays out again do not tell it.
    const auto modeState = [this, workspace]() {
        using Mode = PhosphorZones::AssignmentEntry::Mode;
        struct Place
        {
            bool isAssigned;
            PhosphorZones::AssignmentEntry entry;
            Mode mode;
            QList<int> switches;
            bool operator==(const Place&) const = default;
        };
        std::vector<Place> places;
        if (const auto* const layouts = m_runtime->layoutManager()) {
            const int desktop = static_cast<int>(m_compositor->workspacePosition(workspace));
            for (const OutputId id : m_compositor->outputs().ids()) {
                for (const QString& screen : QStringList{screenIdForOutput(id)} + partsOf(id)) {
                    places.push_back({layouts->hasEnabledAssignment(screen, desktop, {}),
                                      layouts->exactContextEntry(screen, desktop, {}),
                                      layouts->modeForScreen(screen, desktop, {}),
                                      sessionSwitchesFor(*layouts, screen, desktop)});
                }
            }
        }
        const auto* const settings = m_runtime->settings();
        return std::tuple(std::move(places), settings->disabledDesktops(Mode::Snapping),
                          settings->disabledDesktops(Mode::Autotile), settings->disabledDesktops(Mode::Scrolling),
                          m_compositor->workspaceLayoutMode(workspace),
                          std::string(m_compositor->workspaceLayoutScriptId(workspace)));
    };
    const auto before = modeState();
    const bool isWhollyOff = stored == WorkspaceLayoutMode::Off;
    const QString part = partInUse(workspace, output);
    const bool isOff = !isWhollyOff && !part.isEmpty() && isPartOff(workspace, part);
    const QString place = part.isEmpty() ? screenIdForOutput(output) : part;
    NextLayoutMode chosen{mode ? *mode : stored, std::nullopt};
    bool endsOffOfPart = false;
    std::optional<LayoutModeFault> partFault;
    if (mode) {
        chosen.fault = layoutModeFault(workspace, place, *mode);
    } else {
        // A part that is off comes back with the mode that it has, which can be another one than that of its workspace.
        if (isOff) {
            const int desktop = static_cast<int>(m_compositor->workspacePosition(workspace));
            chosen.mode = workspaceModeOf(m_runtime->layoutManager()->modeForScreen(part, desktop, {}));
            partFault = layoutModeFault(workspace, part, chosen.mode);
            endsOffOfPart = !partFault;
        }
        if (!endsOffOfPart) {
            const NextLayoutMode next = nextLayoutModeOn(workspace, place);
            // The own mode of the part stops each other one. The reason is then why the part does not get its own.
            chosen =
                partFault && next.fault == LayoutModeFault::ModeRule ? NextLayoutMode{chosen.mode, partFault} : next;
        }
    }
    // The next mode can be the one that the workspace has. It then keeps the script of the user.
    const bool keepsMode = !mode && !isWhollyOff && engineModeOf(chosen.mode) == engineModeOf(stored);
    const WorkspaceLayoutMode target = keepsMode ? stored : chosen.mode;
    if (chosen.fault) {
        showLayoutModeFault(*chosen.fault, target, output);
        return LayoutModeKeyResult::Refused;
    }

    // The mode of the settings can be tiling too.
    const QScopedValueRollback<bool> tilingChoice(
        m_isTilingChoice,
        target == WorkspaceLayoutMode::Default || engineModeOf(target) == PhosphorZones::AssignmentEntry::Autotile);
    m_screensOfKey.clear();
    const auto choose = [&] {
        if (keepsMode) {
            return applyWorkspaceLayoutMode(workspace, ModeChange::Chosen);
        }
        // The settings can have turned the placement off since the user chose this mode.
        if (stored == target && m_compositor->workspaceLayoutScriptId(workspace) == scriptId) {
            return applyWorkspaceLayoutMode(workspace, ModeChange::Chosen);
        }
        return m_compositor->setWorkspaceLayoutMode(workspace, target, scriptId);
    };
    bool isSaved = false;
    if (target == WorkspaceLayoutMode::Off && !isWhollyOff && !part.isEmpty()) {
        isSaved = setPartOff(workspace, part, true);
    } else if (endsOffOfPart) {
        isSaved = setPartOff(workspace, part, false);
    } else if (isWhollyOff) {
        isSaved = choose();
    } else {
        isSaved = chooseOnPlace(workspace, place, choose);
    }
    if (!isSaved) {
        showLayoutModeFault(LayoutModeFault::NotSaved, target, output);
    } else if (m_isTilingChoice) {
        // The mode is saved, but it starts only when the user gives the desktop an algorithm.
        const std::optional<OutputId> lacking = endsOffOfPart
            ? (lacksAlgorithm(workspace, place) ? std::optional(output) : std::nullopt)
            : outputWithoutAlgorithm(workspace, output);
        if (lacking) {
            showLayoutModeFault(LayoutModeFault::NoLayout, target, *lacking);
        } else if (!m_screensOfKey.contains(place)) {
            // The key changed nothing here, for example the second time, so the engine does not give the reason.
            showModeInEffectOff(workspace, place, output);
        }
    }
    if (!isSaved) {
        return LayoutModeKeyResult::NotSaved;
    }
    return modeState() != before ? LayoutModeKeyResult::Changed : LayoutModeKeyResult::Unchanged;
}

std::expected<void, PlacementController::LayoutModeFault>
PlacementController::chooseLayoutModeOn(WorkspaceId workspace, OutputId output, const QString& part,
                                        WorkspaceLayoutMode mode)
{
    const bool isPart = m_running && partsOf(output).contains(part);
    const QString place = isPart ? part : screenIdForOutput(output);
    if (m_running && m_runtime->layoutManager()) {
        // The user can have repaired the file, and the check reads its entries.
        m_runtime->layoutManager()->rereadRulesAfterFailure();
        if (const auto fault = layoutModeFault(workspace, place, mode)) {
            qCInfo(lcPhosphorPlacement) << "The mode of" << place << "stays, because of"
                                        << PhosphorEngineRuntime::LayoutService::modeChoiceFaultName(*fault);
            return std::unexpected(*fault);
        }
    }
    const QScopedValueRollback<bool> tilingChoice(m_isTilingChoice,
                                                  engineModeOf(mode) == PhosphorZones::AssignmentEntry::Autotile);
    bool isSaved = false;
    if (!m_running || m_compositor->workspaceLayoutMode(workspace) == WorkspaceLayoutMode::Off
        || (mode == WorkspaceLayoutMode::Off && !isPart)) {
        isSaved = chooseWorkspaceLayoutMode(workspace, mode);
    } else if (mode == WorkspaceLayoutMode::Off) {
        isSaved = setPartOff(workspace, part, true);
    } else {
        isSaved = chooseOnPlace(workspace, place, [&] {
            return chooseWorkspaceLayoutMode(workspace, mode);
        });
    }
    if (!isSaved) {
        return std::unexpected(LayoutModeFault::NotSaved);
    }
    // One message for each choice. The caller tells it when this place lacks the algorithm.
    if (m_isTilingChoice && !lacksAlgorithm(workspace, place)) {
        if (const auto lacking = outputWithoutAlgorithm(workspace, output)) {
            showLayoutModeFault(LayoutModeFault::NoLayout, mode, *lacking);
        }
    }
    return {};
}

std::expected<void, PlacementController::LayoutModeFault>
PlacementController::applyCustomModeOn(WorkspaceId workspace, const QStringList& places, bool isSinglePart,
                                       const QString& modeId)
{
    if (!m_compositor || !m_running || !m_runtime || !m_runtime->modeRegistry() || !m_runtime->layoutManager()
        || !m_runtime->layoutService() || !m_runtime->settings()) {
        return std::unexpected(LayoutModeFault::WrongValue);
    }
    if (!m_runtime->modeRegistry()->contains(modeId)) {
        return std::unexpected(LayoutModeFault::WrongValue);
    }
    if (!m_runtime->modeEnabledById(modeId)) {
        return std::unexpected(LayoutModeFault::ModeOff);
    }
    const WorkspaceHot* const wh = m_compositor->workspaces().hot(workspace);
    const int desktop = static_cast<int>(m_compositor->workspacePosition(workspace));
    if (!wh || desktop < 1 || places.isEmpty()) {
        return std::unexpected(LayoutModeFault::WrongValue);
    }
    auto* const layouts = m_runtime->layoutManager();
    layouts->rereadRulesAfterFailure();

    QList<PhosphorZones::LayoutRegistry::AssignmentUpdate> updates;
    updates.reserve(places.size());
    for (const QString& place : places) {
        if (place.isEmpty()) {
            continue;
        }
        PhosphorZones::LayoutRegistry::AssignmentUpdate update;
        update.screenId = place;
        update.virtualDesktop = desktop;
        update.activity = QString{};
        update.entry = layouts->assignmentWriteSeed(place, desktop, QString{});
        update.entry.setModeId(modeId);
        updates.append(std::move(update));
    }
    if (updates.isEmpty()) {
        return std::unexpected(LayoutModeFault::WrongValue);
    }

    const bool wasOff = wh->layoutMode == WorkspaceLayoutMode::Off || m_offWorkspaces.contains(workspace.raw);
    QStringList cleared;
    for (const auto& update : std::as_const(updates)) {
        cleared.append(update.screenId);
        if (!isSinglePart && wasOff && !PhosphorIdentity::VirtualScreenId::isVirtual(update.screenId)) {
            cleared.append(partsOf(outputIdForScreenId(update.screenId)));
        }
    }
    if (wasOff && !isSinglePart) {
        const QString suffix = QLatin1Char('/') + QString::number(desktop);
        for (const QString& entry : offEntries()) {
            const QString screenId = entry.chopped(suffix.size());
            if (entry.endsWith(suffix) && !outputIdForScreenId(screenId).isValid() && !cleared.contains(screenId)) {
                cleared.append(screenId);
            }
        }
        if (const auto given = m_givenOff.find(workspace.raw); given != m_givenOff.end()) {
            std::ranges::copy_if(std::as_const(given->second), std::back_inserter(cleared), [&](const QString& place) {
                return !cleared.contains(place);
            });
        }
    }
    const QStringList offToClear = offEntriesOf(cleared, desktop);

    // Save the custom mode assignment and clear disabled entries atomically before updating workspace state.
    if (offToClear.isEmpty()) {
        if (!m_runtime->layoutService()->applyAssignmentUpdates(updates, /*sessionOnly=*/false)) {
            return std::unexpected(LayoutModeFault::NotSaved);
        }
    } else {
        const bool saved =
            m_runtime->settings()->removeDisabledDesktops(offToClear, [&](const QList<PhosphorRules::Rule>& rules) {
                return layouts->saveAssignmentEntries(updates, rules);
            });
        if (!saved) {
            return std::unexpected(LayoutModeFault::NotSaved);
        }
    }

    WorkspaceHot* const hot = m_compositor->workspaces().hot(workspace);
    const bool clearedWorkspaceOff = hot && hot->layoutMode == WorkspaceLayoutMode::Off;
    if (clearedWorkspaceOff) {
        hot->layoutMode = WorkspaceLayoutMode::Default;
        if (WorkspaceCold* const cold = m_compositor->workspaces().cold(workspace)) {
            cold->layoutScriptId.clear();
        }
    }
    if (wasOff && (!isSinglePart || clearedWorkspaceOff)) {
        m_offWorkspaces.erase(workspace.raw);
        m_givenOff.erase(workspace.raw);
    }
    if (isSinglePart) {
        if (const auto unsaved = m_unsavedModeWorkspaces.find(workspace.raw);
            unsaved != m_unsavedModeWorkspaces.end()) {
            unsaved->second.removeAll(updates.front().screenId);
        }
    } else {
        m_unsavedModeWorkspaces.erase(workspace.raw);
    }

    if (!offToClear.isEmpty()) {
        QSet<QString> changedScreens;
        for (const auto& update : std::as_const(updates)) {
            changedScreens.insert(update.screenId);
            if (!PhosphorIdentity::VirtualScreenId::isVirtual(update.screenId)) {
                for (const QString& partName : partsOf(outputIdForScreenId(update.screenId))) {
                    changedScreens.insert(partName);
                }
            }
        }
        layOutAfterOff(workspace, cleared, changedScreens);
        if (!changedScreens.isEmpty()) {
            m_runtime->layoutService()->applyAssignmentChangesFor(changedScreens);
        }
    }
    if (clearedWorkspaceOff) {
        Q_EMIT workspaceLayoutModeChanged(workspace);
    }
    Q_EMIT runningLayoutModesChanged();
    return {};
}

std::expected<void, PlacementController::LayoutModeFault>
PlacementController::chooseModeIdOn(WorkspaceId workspace, OutputId output, const QString& part, const QString& modeId)
{
    if (!m_compositor) {
        return std::unexpected(LayoutModeFault::WrongValue);
    }
    if (modeId == QLatin1String("off") || modeId.isEmpty()) {
        return chooseLayoutModeOn(workspace, output, part, WorkspaceLayoutMode::Off);
    }
    if (modeId == PhosphorLayout::ModeId::Snapping) {
        return chooseLayoutModeOn(workspace, output, part, WorkspaceLayoutMode::Snap);
    }
    if (modeId == PhosphorLayout::ModeId::Autotile || modeId == QLatin1String("tiling")) {
        const WorkspaceLayoutMode stored = m_compositor->workspaceLayoutMode(workspace);
        const WorkspaceLayoutMode next =
            stored == WorkspaceLayoutMode::Luau ? WorkspaceLayoutMode::Luau : WorkspaceLayoutMode::Autotile;
        return chooseLayoutModeOn(workspace, output, part, next);
    }
    if (modeId == PhosphorLayout::ModeId::Scrolling) {
        return chooseLayoutModeOn(workspace, output, part, WorkspaceLayoutMode::Scroll);
    }
    const bool isPart = partsOf(output).contains(part);
    const QString place = isPart ? part : screenIdForOutput(output);
    return applyCustomModeOn(workspace, place.isEmpty() ? QStringList{} : QStringList{place}, isPart, modeId);
}

std::expected<void, PlacementController::LayoutModeFault>
PlacementController::chooseWorkspaceModeId(WorkspaceId workspace, const QString& modeId)
{
    if (!m_compositor || !workspace.isValid()) {
        return std::unexpected(LayoutModeFault::WrongValue);
    }
    const bool isBuiltIn = modeId == QLatin1String("off") || modeId.isEmpty()
        || modeId == PhosphorLayout::ModeId::Snapping || modeId == PhosphorLayout::ModeId::Autotile
        || modeId == QLatin1String("tiling") || modeId == PhosphorLayout::ModeId::Scrolling;
    const std::vector<OutputId> outputs = outputsOfWorkspace(workspace);
    if (isBuiltIn) {
        const OutputId primary = outputs.empty() ? m_compositor->primaryOutput() : outputs.front();
        if (!primary.isValid()) {
            return std::unexpected(LayoutModeFault::WrongValue);
        }
        return chooseModeIdOn(workspace, primary, QString{}, modeId);
    }
    QStringList places;
    for (const OutputId oid : outputs) {
        const QString screenId = screenIdForOutput(oid);
        if (!screenId.isEmpty() && !places.contains(screenId)) {
            places.append(screenId);
        }
    }
    if (places.isEmpty()) {
        const OutputId primary = m_compositor->primaryOutput();
        if (const QString screenId = primary.isValid() ? screenIdForOutput(primary) : QString(); !screenId.isEmpty()) {
            places.append(screenId);
        }
    }
    return applyCustomModeOn(workspace, places, /*isSinglePart=*/false, modeId);
}

void PlacementController::handleSplitChanged(const QString& screenId)
{
    const auto* const screens = m_runtime ? m_runtime->screenManager() : nullptr;
    if (!m_running || !screens || screenId.isEmpty()) {
        return;
    }
    m_compositor->noteStripChange(outputIdForScreenId(screenId));
    const QStringList parts =
        screens->hasVirtualScreens(screenId) ? screens->virtualScreenIdsFor(screenId) : QStringList{};
    const auto known = m_parts.constFind(screenId);
    const bool isFirst = known == m_parts.cend();
    if (!isFirst && *known == parts) {
        // The parts are the same ones, but they can have other names and areas.
        forgetStripsOfMovedParts(outputIdForScreenId(screenId));
        return;
    }
    m_parts.insert(screenId, parts);
    m_layoutModes.clear();
    forgetStrips(outputIdForScreenId(screenId));
    // A part has a number, so a new split gives the number of an old part to a different one. The first call only
    // looks for parts that went away while this program did not run.
    // "Off" of a whole workspace stays on each part that there still is.
    const auto isWhollyOff = [&](const QString& entry) {
        const WorkspaceId workspace =
            m_compositor->workspaceAtPosition(entry.mid(entry.lastIndexOf(QLatin1Char('/')) + 1).toUInt());
        return workspace.isValid() && m_compositor->workspaceLayoutMode(workspace) == WorkspaceLayoutMode::Off;
    };
    if (auto* const layouts = m_runtime->layoutManager()) {
        // The user can have repaired the file, and the list below starts from its entries.
        layouts->rereadRulesAfterFailure();
    }
    QStringList stale = offEntries();
    stale.removeIf([&](const QString& entry) {
        const QString part = entry.left(entry.lastIndexOf(QLatin1Char('/')));
        return !PhosphorIdentity::VirtualScreenId::isVirtual(part)
            || !PhosphorIdentity::VirtualScreenId::samePhysical(part, screenId)
            || (parts.contains(part) && (isFirst || isWhollyOff(entry)));
    });
    if (!isFirst) {
        // "Off" of the whole workspace in an earlier session names the output too.
        QStringList outputs = outputEntriesOf(stale);
        outputs.removeIf(isWhollyOff);
        stale.append(outputs);
    }
    const bool isSaved = removeOffEntries(stale);
    if (!isSaved) {
        qCWarning(lcPhosphorPlacement) << "The engine cannot save the end of off on the old parts of" << screenId;
    }
    if (isFirst) {
        return;
    }
    // The windows of a part that was off get their places in the new split.
    QSet<QString> shown;
    for (const WorkspaceId workspace : m_compositor->orderedWorkspaces()) {
        const QString suffix = QLatin1Char('/') + QString::number(m_compositor->workspacePosition(workspace));
        if (m_compositor->workspaceLayoutMode(workspace) == WorkspaceLayoutMode::Off
            || std::ranges::none_of(stale, [&](const QString& entry) {
                   return entry.endsWith(suffix);
               })) {
            continue;
        }
        if (isSaved) {
            layOutAfterOff(workspace, parts.isEmpty() ? QStringList{screenId} : parts, shown);
        } else {
            // The next choice of a mode puts the lists right.
            QStringList screenIds;
            for (const QString& entry : std::as_const(stale)) {
                if (entry.endsWith(suffix)) {
                    screenIds.append(entry.chopped(suffix.size()));
                }
            }
            noteUnsavedMode(workspace, screenIds);
        }
    }
    if (auto* const layouts = m_runtime->layoutService(); layouts && !shown.isEmpty()) {
        layouts->applyAssignmentChangesFor(shown);
    }
    Q_EMIT runningLayoutModesChanged();
    // A new part can have the number of an old one.
    for (auto& [workspace, places] : m_givenOff) {
        places.removeIf([&](const QString& place) {
            return PhosphorIdentity::VirtualScreenId::isVirtual(place)
                && PhosphorIdentity::VirtualScreenId::samePhysical(place, screenId) && !parts.contains(place);
        });
    }
    // "Off" of a whole workspace also names the new parts.
    for (const WorkspaceId workspace : m_compositor->orderedWorkspaces()) {
        if (m_compositor->workspaceLayoutMode(workspace) == WorkspaceLayoutMode::Off) {
            applyWorkspaceLayoutMode(workspace, ModeChange::Reapplied, {screenId});
        }
    }
}

bool PlacementController::chooseWorkspaceLayoutMode(WorkspaceId workspace, WorkspaceLayoutMode mode)
{
    if (m_compositor->workspaceLayoutMode(workspace) != mode) {
        return m_compositor->setWorkspaceLayoutMode(workspace, mode);
    }
    // The settings can have turned the placement off since the user chose this mode.
    return applyWorkspaceLayoutMode(workspace, ModeChange::Chosen);
}

void PlacementController::reapplyLayoutModes()
{
    if (!m_running) {
        return;
    }
    QStringList cameOn;
    for (const OutputId output : m_compositor->outputs().ids()) {
        const OutputHot* const hot = m_compositor->outputs().hot(output);
        if (hot && hot->enabled && m_outputsWithModes.insert(output.raw).second) {
            cameOn.append(screenIdForOutput(output));
        }
    }
    for (const WorkspaceId workspace : m_compositor->orderedWorkspaces()) {
        if (m_compositor->workspaceLayoutMode(workspace) == WorkspaceLayoutMode::Off) {
            // The next mode ends "off", also when no output is on yet.
            m_offWorkspaces.insert(workspace.raw);
        }
        if (cameOn.isEmpty()) {
            continue;
        }
        if (hasModeToApply(workspace)) {
            applyWorkspaceLayoutMode(workspace, ModeChange::Reapplied, cameOn);
        }
    }
    applyModesOfMovedWorkspaces();
}

bool PlacementController::hasModeToApply(WorkspaceId workspace) const
{
    return m_compositor->workspaceLayoutMode(workspace) != WorkspaceLayoutMode::Default
        || m_waitingModes.contains(workspace.raw) || m_givenModes.contains(workspace.raw)
        || m_offWorkspaces.contains(workspace.raw);
}

void PlacementController::applyModesOfMovedWorkspaces()
{
    if (!m_running) {
        return;
    }
    if (m_compositor->workspaceSwitchMode() != WorkspaceSwitchMode::PerOutput) {
        if (std::exchange(m_outputOfWorkspace, {}).empty()) {
            return;
        }
        // Each workspace shows on all outputs from now on.
        QStringList screens;
        for (const OutputId output : m_compositor->outputs().ids()) {
            if (m_outputsWithModes.contains(output.raw)) {
                screens.append(screenIdForOutput(output));
            }
        }
        for (const WorkspaceId workspace : m_compositor->orderedWorkspaces()) {
            if (hasModeToApply(workspace)) {
                applyWorkspaceLayoutMode(workspace, ModeChange::Reapplied, screens);
            }
        }
        return;
    }
    for (const WorkspaceId workspace : m_compositor->orderedWorkspaces()) {
        const WorkspaceHot* const hot = m_compositor->workspaces().hot(workspace);
        if (!hot || !hot->output.isValid()) {
            continue;
        }
        const auto [known, isNew] = m_outputOfWorkspace.try_emplace(workspace.raw, hot->output);
        // An output that is off or new has no final name yet. reapplyLayoutModes() comes back here when it is on.
        if (isNew || known->second == hot->output || !m_outputsWithModes.contains(hot->output.raw)) {
            continue;
        }
        known->second = hot->output;
        applyWorkspaceLayoutMode(workspace, ModeChange::Reapplied, {screenIdForOutput(hot->output)});
    }
}

bool PlacementController::isModeOfWorkspace(WorkspaceId workspace, const QString& screenId) const
{
    const auto given = m_givenModes.find(workspace.raw);
    if (given == m_givenModes.end()) {
        return false;
    }
    const auto entry = given->second.constFind(screenId);
    const auto* const layouts = m_runtime->layoutManager();
    const int desktop = static_cast<int>(m_compositor->workspacePosition(workspace));
    return entry != given->second.cend() && layouts->hasEnabledAssignment(screenId, desktop, QString{})
        && layouts->exactContextEntry(screenId, desktop, QString{}).effectiveModeId() == entry->effectiveModeId();
}

bool PlacementController::applyWorkspaceLayoutMode(WorkspaceId workspace, ModeChange change, const QStringList& only)
{
    if (!m_running || !m_compositor || !m_runtime) {
        return true;
    }
    auto* const layoutService = m_runtime->layoutService();
    auto* const layoutManager = m_runtime->layoutManager();
    const WorkspaceHot* const wh = m_compositor->workspaces().hot(workspace);
    const WorkspaceCold* const wc = m_compositor->workspaces().cold(workspace);
    if (!layoutService || !layoutManager || !wh || !wc) {
        return true;
    }
    const std::uint32_t wsPos = m_compositor->workspacePosition(workspace);
    if (wsPos == 0) {
        return true;
    }

    // The end of "off" is one write for all outputs.
    const bool endsOldOff = wh->layoutMode != WorkspaceLayoutMode::Off && m_offWorkspaces.contains(workspace.raw);
    bool isForAll = change == ModeChange::Reapplied ? false : only.isEmpty() || endsOldOff;
    if (change == ModeChange::Reapplied) {
        // No output got the last choice, or "off" did not end, so this one is for all outputs.
        if (const auto waiting = m_waitingModes.find(workspace.raw); waiting != m_waitingModes.end()) {
            change = waiting->second;
            isForAll = true;
        } else if (endsOldOff) {
            change = ModeChange::Restored;
            isForAll = true;
        }
    }
    const bool chosen = change == ModeChange::Chosen;
    const bool turnsOn = chosen || change == ModeChange::ChosenBefore;

    QStringList targetScreens;
    QStringList targetParts; ///< The parts of the split ones
    auto appendOutputScreen = [&](OutputId oid) {
        const OutputHot* const oh = m_compositor->outputs().hot(oid);
        const OutputCold* const oc = m_compositor->outputs().cold(oid);
        if (!oh || !oh->enabled || !oc || oc->name.empty()) {
            return;
        }
        const QString screenId = PhosphorScreens::ScreenIdentity::idForName(utf8ToQString(oc->name));
        if (!screenId.isEmpty() && !targetScreens.contains(screenId) && (isForAll || only.contains(screenId))) {
            targetScreens.append(screenId);
            targetParts.append(partsOf(oid));
        }
    };
    if (m_compositor->workspaceSwitchMode() == WorkspaceSwitchMode::PerOutput && wh->output.isValid()) {
        appendOutputScreen(wh->output);
    } else {
        for (const OutputId oid : m_compositor->outputs().ids()) {
            appendOutputScreen(oid);
        }
    }
    if (targetScreens.isEmpty()) {
        if (change != ModeChange::Reapplied) {
            m_waitingModes.insert_or_assign(workspace.raw, turnsOn ? ModeChange::ChosenBefore : change);
        }
        return true;
    }
    m_waitingModes.erase(workspace.raw);

    const int desktopNum = static_cast<int>(wsPos);
    const auto refused = [&] {
        qCWarning(lcPhosphorPlacement) << "The engine cannot save the layout mode of workspace" << desktopNum;
        // A stored mode stays the mode of the workspace, and the user can choose it again to save it.
        if (!chosen) {
            noteUnsavedMode(workspace, {});
        }
        return !chosen;
    };
    // A mode that the user chooses, or the end of Off, turns the placement on again. A start or a new output applies
    // the stored mode, and then the choice of the settings stays.
    const bool wasOff = m_offWorkspaces.contains(workspace.raw);
    if (change != ModeChange::Reapplied) {
        // The user can have repaired the file, and the lists below start from its entries.
        layoutManager->rereadRulesAfterFailure();
    }
    const bool off = wh->layoutMode == WorkspaceLayoutMode::Off;
    // The lists have no fallback from a part to its output, so "off" names each part.
    QStringList switched = targetScreens + targetParts;
    QStringList offParts;
    if (turnsOn && !off && !wasOff) {
        // A choice for all parts also turns on one that is off for this mode only.
        const auto chosenMode = m_chosenPlace.isEmpty() ? engineModeOf(wh->layoutMode) : std::nullopt;
        std::ranges::copy_if(targetParts, std::back_inserter(offParts), [&](const QString& part) {
            return !m_partsKeptOff.contains(part)
                && (isPartOff(workspace, part)
                    || (chosenMode && m_runtime->settings()->isDesktopDisabled(*chosenMode, part, desktopNum)));
        });
        // An earlier change can be saved only in some of the lists, and this choice puts them right.
        if (const auto unsaved = m_unsavedModeWorkspaces.find(workspace.raw);
            unsaved != m_unsavedModeWorkspaces.end()) {
            std::ranges::copy_if(unsaved->second, std::back_inserter(offParts), [&](const QString& screenId) {
                return !m_partsKeptOff.contains(screenId) && !offParts.contains(screenId);
            });
        }
        // The mode of the settings leaves what they turn off on whole outputs.
        QStringList outputs = wh->layoutMode == WorkspaceLayoutMode::Default ? QStringList{} : targetScreens;
        if (!m_chosenPlace.isEmpty()) {
            // The other outputs get the mode too, but what the user turned off there stays off.
            const QString chosenOutput = PhosphorIdentity::VirtualScreenId::extractPhysicalId(m_chosenPlace);
            outputs.removeIf([&](const QString& screenId) {
                return screenId != chosenOutput;
            });
            using Mode = PhosphorZones::AssignmentEntry::Mode;
            // The part can also be off for some modes only.
            if (!outputs.isEmpty() && m_chosenPlace != chosenOutput && !offParts.contains(m_chosenPlace)
                && std::ranges::any_of(std::array{Mode::Snapping, Mode::Autotile, Mode::Scrolling}, [&](Mode mode) {
                       return m_runtime->settings()->isDesktopDisabled(mode, m_chosenPlace, desktopNum);
                   })) {
                offParts.append(m_chosenPlace);
            }
        }
        switched = outputs + offParts;
    }
    if (off) {
        m_offWorkspaces.insert(workspace.raw);
    }
    const auto saved = [&] {
        if (turnsOn) {
            m_unsavedModeWorkspaces.erase(workspace.raw);
        }
        return true;
    };
    if (off) {
        QSet<QString>& givenOff = m_givenOff[workspace.raw];
        if (change == ModeChange::Reapplied) {
            // The settings can have turned a place on again, or given it a mode.
            const auto hasOwnChoice = [&](const QString& place) {
                using Mode = PhosphorZones::AssignmentEntry::Mode;
                const bool isOff =
                    std::ranges::all_of(std::array{Mode::Snapping, Mode::Autotile, Mode::Scrolling}, [&](Mode mode) {
                        return m_runtime->settings()->isDesktopDisabled(mode, place, desktopNum);
                    });
                if (isOff) {
                    return false;
                }
                // A part of a monitor that is off counts only what names the part.
                const bool hasMode = PhosphorIdentity::VirtualScreenId::isVirtual(place)
                    ? layoutManager->hasEnabledAssignment(place, desktopNum, QString{})
                    : layoutManager->assignsMode(place, desktopNum, QString{});
                return givenOff.contains(place) || !sessionSwitchesFor(*layoutManager, place, desktopNum).isEmpty()
                    || (hasMode && !isModeOfWorkspace(workspace, place));
            };
            switched.removeIf([&](const QString& place) {
                return hasOwnChoice(place) || hasOwnChoice(PhosphorIdentity::VirtualScreenId::extractPhysicalId(place));
            });
        }
        bool isPartial = false;
        if (switched.isEmpty() || setWorkspacePlacementDisabled(switched, desktopNum, true, &isPartial)) {
            givenOff.unite(QSet<QString>(switched.cbegin(), switched.cend()));
            return saved();
        }
        if (isPartial) {
            // The user can choose the old mode again to remove the part that was saved.
            noteUnsavedMode(workspace, switched);
        } else if (chosen && !wasOff) {
            // The workspace keeps its old mode, so the entries of the user in the lists stay the user's.
            m_offWorkspaces.erase(workspace.raw);
        }
        return refused();
    }
    const bool endsOff = wasOff || !offParts.isEmpty() || (turnsOn && wh->layoutMode != WorkspaceLayoutMode::Default);
    QStringList cleared = switched;
    if (wasOff) {
        // "Off" can have named a monitor that is away now.
        const QString suffix = QLatin1Char('/') + QString::number(desktopNum);
        for (const QString& entry : offEntries()) {
            const QString screenId = entry.chopped(suffix.size());
            if (entry.endsWith(suffix) && !outputIdForScreenId(screenId).isValid()) {
                cleared.append(screenId);
            }
        }
        // The workspace can have been on another output.
        if (const auto given = m_givenOff.find(workspace.raw); given != m_givenOff.end()) {
            std::ranges::copy_if(std::as_const(given->second), std::back_inserter(cleared), [&](const QString& place) {
                return !cleared.contains(place);
            });
        }
    }
    QSet<QString> changedScreens;
    QList<PhosphorZones::LayoutRegistry::AssignmentUpdate> updates;
    // All or nothing: the assignments and the end of "off" are one write, so a refused one changes nothing.
    const auto save = [&] {
        if (!endsOff) {
            return layoutManager->saveAssignmentEntries(updates);
        }
        layoutManager->rereadRulesAfterFailure();
        return m_runtime->settings()->removeDisabledDesktops(
            offEntriesOf(cleared, desktopNum), [&](const QList<PhosphorRules::Rule>& rules) {
                return layoutManager->saveAssignmentEntries(updates, rules);
            });
    };
    if (wh->layoutMode == WorkspaceLayoutMode::Default) {
        QList<PhosphorZones::LayoutRegistry::AssignmentUpdate> sessionUpdates;
        for (const QString& screenId : targetScreens) {
            const auto clearedAt = [&](int desktop) {
                return PhosphorZones::LayoutRegistry::AssignmentUpdate{.screenId = screenId,
                                                                       .virtualDesktop = desktop,
                                                                       .activity = {},
                                                                       .entry = {},
                                                                       .isCleared = true};
            };
            // A rule that is off has no effect, so it stays. A saved clear would remove it.
            // Only the user ends an assignment that something else made.
            if (turnsOn ? layoutManager->hasEnabledAssignment(screenId, desktopNum, QString{})
                        : isModeOfWorkspace(workspace, screenId)) {
                updates.append(clearedAt(desktopNum));
                changedScreens.insert(screenId);
            } else if (change != ModeChange::Reapplied) {
                for (const int desktop : sessionSwitchesFor(*layoutManager, screenId, desktopNum)) {
                    sessionUpdates.append(clearedAt(desktop));
                    changedScreens.insert(screenId);
                }
            }
        }
        if (!save()) {
            return refused();
        }
        layoutManager->setSessionAssignmentEntries(sessionUpdates);
        if (const auto given = m_givenModes.find(workspace.raw); given != m_givenModes.end()) {
            for (const QString& screenId : std::as_const(targetScreens)) {
                given->second.remove(screenId);
            }
            if (given->second.isEmpty()) {
                m_givenModes.erase(given);
            }
        }
    } else {
        PhosphorZones::AssignmentEntry::Mode targetMode = PhosphorZones::AssignmentEntry::Snapping;
        const QString algorithm = requestedAlgorithm(workspace);
        switch (wh->layoutMode) {
        case WorkspaceLayoutMode::Scroll:
            targetMode = PhosphorZones::AssignmentEntry::Scrolling;
            break;
        case WorkspaceLayoutMode::Snap:
            targetMode = PhosphorZones::AssignmentEntry::Snapping;
            break;
        case WorkspaceLayoutMode::Autotile:
            targetMode = PhosphorZones::AssignmentEntry::Autotile;
            if (algorithm.isEmpty() && !wc->layoutScriptId.empty()) {
                qCWarning(lcPhosphorPlacement) << "Workspace" << desktopNum << "asks for the unknown algorithm"
                                               << utf8ToQString(wc->layoutScriptId);
            }
            break;
        case WorkspaceLayoutMode::Luau:
            targetMode = PhosphorZones::AssignmentEntry::Autotile;
            break;
        case WorkspaceLayoutMode::Default:
        case WorkspaceLayoutMode::Off:
            break;
        }
        for (const QString& screenId : targetScreens) {
            const bool isRuleOn = layoutManager->hasEnabledAssignment(screenId, desktopNum, QString{});
            const bool isSwitched = !sessionSwitchesFor(*layoutManager, screenId, desktopNum).isEmpty();
            if (change == ModeChange::Reapplied) {
                // An output that came on keeps the choice that something else made for it. The engine does not tell who
                // made an assignment, so one with the mode of the workspace counts as its own, for example at a start.
                const PhosphorZones::AssignmentEntry present =
                    layoutManager->exactContextEntry(screenId, desktopNum, QString{});
                const bool hasMode = isRuleOn
                    && layoutManager->exactContextDeclaresEngineMode(screenId, desktopNum, QString{})
                    && present.effectiveModeId() == PhosphorZones::AssignmentEntry::wireStringForMode(targetMode);
                const bool isOwn = hasMode || isModeOfWorkspace(workspace, screenId);
                const auto given = m_givenModes.find(workspace.raw);
                // The user can have picked another algorithm for this monitor only.
                const bool hasOtherAlgorithm = hasMode && !algorithm.isEmpty() && present.tilingAlgorithm != algorithm
                    && (given == m_givenModes.end()
                        || given->second.value(screenId).tilingAlgorithm != present.tilingAlgorithm);
                const bool isSwitchedOff =
                    !isRuleOn && layoutManager->hasExplicitAssignment(screenId, desktopNum, QString{});
                if (isSwitched || hasOtherAlgorithm
                    || (!isOwn && (isSwitchedOff || layoutManager->assignsMode(screenId, desktopNum, QString{})))) {
                    continue;
                }
            }
            PhosphorZones::AssignmentEntry entry = layoutManager->assignmentWriteSeed(screenId, desktopNum, QString{});
            entry.setModeId(PhosphorZones::AssignmentEntry::wireStringForMode(targetMode));
            if (!algorithm.isEmpty()) {
                entry.tilingAlgorithm = algorithm;
            }
            const bool alreadySame = layoutManager->hasExplicitAssignment(screenId, desktopNum, QString{})
                && layoutManager->exactContextDeclaresEngineMode(screenId, desktopNum, QString{})
                && (layoutManager->exactContextEntry(screenId, desktopNum, QString{}) == entry);
            // The save also ends a switch of the mode that was only for this session, and it turns the rule on.
            if (!alreadySame
                || (change != ModeChange::Reapplied
                    && (!isRuleOn || isSwitched
                        || layoutManager->modeForScreen(screenId, desktopNum, QString{}) != targetMode))) {
                changedScreens.insert(screenId);
            }
            updates.append({.screenId = screenId, .virtualDesktop = desktopNum, .activity = {}, .entry = entry});
        }
        QStringList given;
        for (const auto& update : std::as_const(updates)) {
            given.append(update.screenId);
        }
        const auto noteGiven = [&] {
            for (const QString& screenId : std::as_const(given)) {
                m_givenModes[workspace.raw].insert(screenId,
                                                   layoutManager->exactContextEntry(screenId, desktopNum, QString{}));
            }
        };
        if (chosen) {
            if (!save()) {
                return refused();
            }
            noteGiven();
        } else {
            // A stored mode runs also while the engine cannot save it. The other screens keep a switch that is only for
            // this session.
            updates.removeIf([&](const auto& update) {
                return !changedScreens.contains(update.screenId);
            });
            for (const auto& update : std::as_const(updates)) {
                layoutManager->setAssignmentEntryDirect(update.screenId, desktopNum, QString{}, update.entry);
            }
            // setAssignmentEntryDirect() does not tell whether it was saved.
            if (!save()) {
                if (endsOff) {
                    noteUnsavedMode(workspace, cleared);
                    return refused();
                }
                (void)refused();
            } else {
                noteGiven();
            }
        }
    }
    if (endsOff) {
        m_offWorkspaces.erase(workspace.raw);
        m_givenOff.erase(workspace.raw);
        // The assignment can be the same as before "off" or saved by a refused choice, so it does not tell about them.
        layOutAfterOff(workspace, wasOff ? switched : offParts, changedScreens);
    }
    if (!changedScreens.isEmpty()) {
        // The engine lays out the parts of a split output and tells about them, and not about the output. It does so
        // for the workspace in view.
        for (const QString& screenId : std::as_const(targetScreens)) {
            const OutputId output = outputIdForScreenId(screenId);
            if (!changedScreens.contains(screenId) || m_compositor->activeWorkspaceForOutput(output) != workspace) {
                continue;
            }
            for (const QString& part : partsOf(output)) {
                // A part with a mode of its own, also for all desktops, does not take the one of the workspace.
                QString assigned;
                layoutManager->assignmentSource(part, desktopNum, QString{}, &assigned);
                if (assigned != part && !isPartOff(workspace, part)) {
                    changedScreens.insert(part);
                }
            }
        }
        m_screensOfKey = changedScreens;
        layoutService->applyAssignmentChangesFor(
            changedScreens, /*announcesMissingLayout=*/!(m_isTilingChoice && outputWithoutAlgorithm(workspace, {})));
    }
    return saved();
}

void PlacementController::resetTouchpadGestureState()
{
    m_gesturePhase = GesturePhase::Idle;
    m_gestureMode = PhosphorEngine::TouchpadGestures::PlacementMode::None;
    m_gestureOutput = {};
    m_gestureScreenId.clear();
    m_gestureWorkArea = {};
    m_gestureStripVertical = false;
    m_gesturePanActive = false;
    m_gestureHasLastTime = false;
    m_gestureLastTimeMs = 0;
    m_pendingSwipeBeginTimeMs = 0;
    m_pendingSwipeFingers = 0;
    m_bufferedSwipeUpdates.clear();
    if (m_pendingGestureConfig.has_value()) {
        m_gestureMachine.setConfig(*m_pendingGestureConfig);
        m_pendingGestureConfig.reset();
    }
}

void PlacementController::cancelActiveTouchpadGesture()
{
    if (m_gesturePhase == GesturePhase::Cancelled && !m_gestureMachine.isActive() && !m_gesturePanActive) {
        return;
    }
    if (m_gesturePhase == GesturePhase::Idle && !m_gestureMachine.isActive() && !m_gesturePanActive) {
        return;
    }
    const bool needDrain = (m_gesturePhase == GesturePhase::PendingSwipe || m_gesturePhase == GesturePhase::Claimed
                            || m_gesturePhase == GesturePhase::Cancelled);
    const auto activeType = m_gestureType;
    const auto outcome = m_gestureMachine.cancel();
    if (outcome.kind == PhosphorEngine::TouchpadGestures::OutcomeKind::CancelScrollPan || m_gesturePanActive) {
        if (m_motionRuntime && m_gestureOutput.isValid()) {
            m_motionRuntime->cancelStripInteractivePan(stripOf(m_gestureOutput, m_gestureScreenId));
        }
    }
    resetTouchpadGestureState();
    if (needDrain) {
        // Keep swallowing remaining Update/End events for the suppressed gesture
        // so Wayland clients never see an unpaired Update or End without Begin.
        m_gesturePhase = GesturePhase::Cancelled;
        m_gestureType = activeType;
    }
}

void PlacementController::replayBufferedSwipeToClients()
{
    if (!m_compositor) {
        m_bufferedSwipeUpdates.clear();
        return;
    }
    m_compositor->forwardPointerSwipeBeginToClients(m_pendingSwipeBeginTimeMs, m_pendingSwipeFingers);
    for (const BufferedSwipeUpdate& upd : m_bufferedSwipeUpdates) {
        m_compositor->forwardPointerSwipeUpdateToClients(upd.timeMs, upd.dx, upd.dy);
    }
    m_bufferedSwipeUpdates.clear();
}

void PlacementController::finishAndDispatchGestureOutcome(
    const PhosphorEngine::TouchpadGestures::GestureOutcome& outcome)
{
    namespace TG = PhosphorEngine::TouchpadGestures;
    const OutputId output = m_gestureOutput;
    const QString screenId = m_gestureScreenId;
    const TG::PlacementMode mode = m_gestureMode;
    const bool hadPan = m_gesturePanActive;

    double commitDeltaPx = outcome.totalPanPx;
    switch (outcome.kind) {
    case TG::OutcomeKind::None:
    case TG::OutcomeKind::CancelScrollPan:
    case TG::OutcomeKind::TriggerAction:
        if (hadPan && m_motionRuntime && output.isValid()) {
            m_motionRuntime->cancelStripInteractivePan(stripOf(output, screenId));
        }
        break;
    case TG::OutcomeKind::CommitScrollPan:
        if (hadPan && m_motionRuntime && output.isValid()) {
            commitDeltaPx = -m_motionRuntime->stripOffset(stripOf(output, screenId));
            m_motionRuntime->endStripInteractivePan(stripOf(output, screenId));
        }
        break;
    }

    // Reset gesture state before synchronous engine dispatch so re-entrant
    // signals (e.g. windowsTileRequested, scrollingScreensChanged) observe Idle.
    resetTouchpadGestureState();

    if (outcome.kind == TG::OutcomeKind::CommitScrollPan) {
        if (m_runtime && m_runtime->scrollingService() && !screenId.isEmpty()) {
            m_runtime->scrollingService()->commitScrollPan(screenId, commitDeltaPx, outcome.velocityPxPerSec);
        }
    } else if (outcome.kind == TG::OutcomeKind::TriggerAction) {
        if (m_runtime && m_runtime->controlService() && !screenId.isEmpty()) {
            const bool isFloatGesture = outcome.action == TG::GestureAction::SnapToggleFloat
                || outcome.action == TG::GestureAction::TileToggleFloat
                || outcome.action == TG::GestureAction::ScrollToggleFloat;
            const ViewId active = m_compositor
                ? (m_compositor->activeView().isValid() ? m_compositor->activeView() : m_lastFocusedView)
                : ViewId{};
            const ViewId floatHolder = active.isValid() ? tileHolderFor(active) : ViewId{};
            const QScopedValueRollback<ViewId> floatToggleGuard(
                m_floatTogglePendingMoveHolder,
                (isFloatGesture && floatHolder.isValid() && m_pendingOutputMoves.contains(floatHolder.raw))
                    ? floatHolder
                    : m_floatTogglePendingMoveHolder);
            m_runtime->controlService()->triggerGestureAction(screenId, static_cast<int>(mode),
                                                              static_cast<int>(outcome.action),
                                                              static_cast<int>(outcome.resolvedDirection));
        }
    }
}

PhosphorEngine::TouchpadGestures::PlacementMode
PlacementController::placementModeForScreen(const QString& screenId) const
{
    namespace TG = PhosphorEngine::TouchpadGestures;
    if (screenId.isEmpty()) {
        return TG::PlacementMode::None;
    }
    if (m_compositor) {
        const OutputId oid = outputIdForScreenId(screenId);
        const WorkspaceId activeWs =
            oid.isValid() ? m_compositor->activeWorkspaceForOutput(oid) : m_compositor->activeWorkspace();
        if (activeWs.isValid()) {
            // The settings can have turned the mode of the workspace off.
            switch (runningLayoutMode(activeWs, screenId)) {
            case WorkspaceLayoutMode::Scroll:
                return TG::PlacementMode::Scroll;
            case WorkspaceLayoutMode::Snap:
                return TG::PlacementMode::Snap;
            case WorkspaceLayoutMode::Autotile:
            case WorkspaceLayoutMode::Luau:
                return TG::PlacementMode::Autotile;
            case WorkspaceLayoutMode::Off:
            case WorkspaceLayoutMode::Default:
                return TG::PlacementMode::None;
            }
        }
    }
    if (m_tilingHandler && m_tilingHandler->isScrollingScreen(screenId)) {
        return TG::PlacementMode::Scroll;
    }
    if (m_tilingHandler && m_tilingHandler->isManagedScreen(screenId)) {
        return TG::PlacementMode::Autotile;
    }
    if (m_runtime && m_runtime->settings() && m_runtime->settings()->snappingEnabled()
        && (!m_runtime->screenModeRouter() || m_runtime->screenModeRouter()->isSnapMode(screenId))) {
        return TG::PlacementMode::Snap;
    }
    return TG::PlacementMode::None;
}

bool PlacementController::resolveGestureTarget(GestureTarget& out) const
{
    namespace TG = PhosphorEngine::TouchpadGestures;
    if (!m_running || !m_compositor || !m_runtime) {
        return false;
    }
    if (m_compositor->isSessionLocked() || m_compositor->interactiveGrab().kind != InteractiveGrabKind::None) {
        return false;
    }
    const OutputId oid = outputAtCursor(*m_compositor);
    if (!oid.isValid() || m_compositor->outputHasFullscreenView(oid)) {
        return false;
    }
    const OutputHot* const oh = m_compositor->outputs().hot(oid);
    const OutputCold* const oc = m_compositor->outputs().cold(oid);
    if (!oh || !oc) {
        return false;
    }
    const QString physicalId = PhosphorScreens::ScreenIdentity::idForName(utf8ToQString(oc->name));
    if (physicalId.isEmpty()) {
        return false;
    }
    QString effectiveId = physicalId;
    if (const auto* const sm = m_runtime->screenManager()) {
        const QPoint cursorPt(static_cast<int>(std::floor(m_compositor->input().pointerX())),
                              static_cast<int>(std::floor(m_compositor->input().pointerY())));
        const QString virtualId = sm->virtualScreenAt(cursorPt, physicalId);
        if (!virtualId.isEmpty()) {
            effectiveId = virtualId;
        }
    }
    const TG::PlacementMode mode = placementModeForScreen(effectiveId);
    if (mode == TG::PlacementMode::None) {
        return false;
    }
    out.output = oid;
    out.screenId = effectiveId;
    const RectI part = partArea(effectiveId);
    out.workArea = part.isEmpty() ? oh->workArea() : oh->workArea().intersected(part);
    out.mode = mode;
    out.stripVertical = (mode == TG::PlacementMode::Scroll) && scrollAxisVerticalForScreen(effectiveId);
    return true;
}

bool PlacementController::handlePointerSwipeBegin(std::uint32_t timeMs, std::uint32_t fingers)
{
    namespace TG = PhosphorEngine::TouchpadGestures;
    if (m_gesturePhase != GesturePhase::Idle) {
        cancelActiveTouchpadGesture();
        resetTouchpadGestureState();
    }
    GestureTarget target;
    if (!resolveGestureTarget(target)) {
        return false;
    }
    if (!m_gestureMachine.beginSwipe(static_cast<int>(fingers), target.mode, target.stripVertical,
                                     /*suppressed=*/false)) {
        return false;
    }
    m_gesturePhase = GesturePhase::PendingSwipe;
    m_gestureType = TG::GestureType::Swipe;
    m_gestureMode = target.mode;
    m_gestureOutput = target.output;
    m_gestureScreenId = target.screenId;
    m_gestureWorkArea = target.workArea;
    m_gestureStripVertical = target.stripVertical;
    m_gesturePanActive = false;
    m_gestureHasLastTime = true;
    m_gestureLastTimeMs = timeMs;
    m_pendingSwipeBeginTimeMs = timeMs;
    m_pendingSwipeFingers = fingers;
    m_bufferedSwipeUpdates.clear();
    return true;
}

bool PlacementController::handlePointerSwipeUpdate(std::uint32_t timeMs, double dx, double dy)
{
    namespace TG = PhosphorEngine::TouchpadGestures;
    if (m_gesturePhase == GesturePhase::Cancelled && m_gestureType == TG::GestureType::Swipe) {
        return true;
    }
    if (m_gesturePhase == GesturePhase::Idle || m_gesturePhase == GesturePhase::Replayed
        || m_gestureType != TG::GestureType::Swipe) {
        return false;
    }
    if (!std::isfinite(dx) || !std::isfinite(dy)) {
        return true;
    }
    double dtSec = 0.016;
    if (m_gestureHasLastTime) {
        const std::uint32_t deltaMs = timeMs - m_gestureLastTimeMs;
        if (deltaMs > 0 && deltaMs < 0x80000000u) {
            dtSec = std::clamp(static_cast<double>(deltaMs) / 1000.0, 0.001, 0.25);
        }
    }
    m_gestureLastTimeMs = timeMs;
    m_gestureHasLastTime = true;

    const TG::SwipeUpdate upd = m_gestureMachine.updateSwipe(dx, dy, dtSec);
    if (!upd.axisLocked && upd.claimed) {
        if (m_bufferedSwipeUpdates.size() < kMaxBufferedSwipeUpdates) {
            m_bufferedSwipeUpdates.push_back(BufferedSwipeUpdate{timeMs, dx, dy});
        }
        return true;
    }
    if (!upd.claimed) {
        replayBufferedSwipeToClients();
        m_gesturePhase = GesturePhase::Replayed;
        return false;
    }

    m_gesturePhase = GesturePhase::Claimed;
    m_bufferedSwipeUpdates.clear();
    if (upd.continuousPan && m_motionRuntime && m_gestureOutput.isValid()) {
        if (!m_gesturePanActive) {
            m_motionRuntime->beginStripInteractivePan(stripOf(m_gestureOutput, m_gestureScreenId),
                                                      m_gestureStripVertical, m_gestureWorkArea,
                                                      partArea(m_gestureScreenId));
            m_gesturePanActive = true;
        }
        m_motionRuntime->updateStripInteractivePan(stripOf(m_gestureOutput, m_gestureScreenId), upd.panDeltaPx);
    }
    return true;
}

bool PlacementController::handlePointerSwipeEnd(std::uint32_t timeMs, bool cancelled)
{
    namespace TG = PhosphorEngine::TouchpadGestures;
    if (m_gesturePhase == GesturePhase::Cancelled && m_gestureType == TG::GestureType::Swipe) {
        resetTouchpadGestureState();
        return true;
    }
    if (m_gesturePhase == GesturePhase::Idle || m_gestureType != TG::GestureType::Swipe) {
        return false;
    }
    if (m_gesturePhase == GesturePhase::Replayed) {
        resetTouchpadGestureState();
        return false;
    }
    if (m_gesturePhase == GesturePhase::PendingSwipe) {
        (void)m_gestureMachine.cancel();
        replayBufferedSwipeToClients();
        resetTouchpadGestureState();
        return false;
    }
    const TG::GestureOutcome outcome = cancelled ? m_gestureMachine.cancel() : m_gestureMachine.endSwipe();
    finishAndDispatchGestureOutcome(outcome);
    Q_UNUSED(timeMs);
    return true;
}

bool PlacementController::handlePointerPinchBegin(std::uint32_t timeMs, std::uint32_t fingers)
{
    namespace TG = PhosphorEngine::TouchpadGestures;
    if (m_gesturePhase != GesturePhase::Idle) {
        cancelActiveTouchpadGesture();
        resetTouchpadGestureState();
    }
    GestureTarget target;
    if (!resolveGestureTarget(target)) {
        return false;
    }
    if (!m_gestureMachine.beginPinch(static_cast<int>(fingers), target.mode, /*suppressed=*/false)) {
        return false;
    }
    m_gesturePhase = GesturePhase::Claimed;
    m_gestureType = TG::GestureType::Pinch;
    m_gestureMode = target.mode;
    m_gestureOutput = target.output;
    m_gestureScreenId = target.screenId;
    m_gestureLastTimeMs = timeMs;
    m_gestureHasLastTime = true;
    return true;
}

bool PlacementController::handlePointerPinchUpdate(std::uint32_t timeMs, double /*dx*/, double /*dy*/, double scale,
                                                   double /*rotation*/)
{
    namespace TG = PhosphorEngine::TouchpadGestures;
    if (m_gesturePhase == GesturePhase::Cancelled && m_gestureType == TG::GestureType::Pinch) {
        return true;
    }
    if (m_gesturePhase != GesturePhase::Claimed || m_gestureType != TG::GestureType::Pinch) {
        return false;
    }
    m_gestureLastTimeMs = timeMs;
    (void)m_gestureMachine.updatePinch(scale);
    return true;
}

bool PlacementController::handlePointerPinchEnd(std::uint32_t timeMs, bool cancelled)
{
    namespace TG = PhosphorEngine::TouchpadGestures;
    if (m_gesturePhase == GesturePhase::Cancelled && m_gestureType == TG::GestureType::Pinch) {
        resetTouchpadGestureState();
        return true;
    }
    if (m_gesturePhase != GesturePhase::Claimed || m_gestureType != TG::GestureType::Pinch) {
        return false;
    }
    const TG::GestureOutcome outcome = cancelled ? m_gestureMachine.cancel() : m_gestureMachine.endPinch();
    finishAndDispatchGestureOutcome(outcome);
    Q_UNUSED(timeMs);
    return true;
}

bool PlacementController::handlePointerHoldBegin(std::uint32_t timeMs, std::uint32_t fingers)
{
    namespace TG = PhosphorEngine::TouchpadGestures;
    if (m_gesturePhase != GesturePhase::Idle) {
        cancelActiveTouchpadGesture();
        resetTouchpadGestureState();
    }
    GestureTarget target;
    if (!resolveGestureTarget(target)) {
        return false;
    }
    if (!m_gestureMachine.beginHold(static_cast<int>(fingers), target.mode, /*suppressed=*/false)) {
        return false;
    }
    m_gesturePhase = GesturePhase::Claimed;
    m_gestureType = TG::GestureType::Hold;
    m_gestureMode = target.mode;
    m_gestureOutput = target.output;
    m_gestureScreenId = target.screenId;
    m_gestureLastTimeMs = timeMs;
    m_gestureHasLastTime = true;
    return true;
}

bool PlacementController::handlePointerHoldEnd(std::uint32_t timeMs, bool cancelled)
{
    namespace TG = PhosphorEngine::TouchpadGestures;
    if (m_gesturePhase == GesturePhase::Cancelled && m_gestureType == TG::GestureType::Hold) {
        resetTouchpadGestureState();
        return true;
    }
    if (m_gesturePhase != GesturePhase::Claimed || m_gestureType != TG::GestureType::Hold) {
        return false;
    }
    const TG::GestureOutcome outcome = cancelled ? m_gestureMachine.cancel() : m_gestureMachine.endHold();
    finishAndDispatchGestureOutcome(outcome);
    Q_UNUSED(timeMs);
    return true;
}

void PlacementController::handlePointerGestureCancelled(std::uint32_t /*timeMs*/)
{
    cancelActiveTouchpadGesture();
}

} // namespace Phosphor

#include "placementcontroller.moc"
