// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <config/PhosphorConfig.h>
#include <core/Compositor.h>
#include <ipc/ConfigIpcTarget.h>
#include <ipc/PluginsIpcTarget.h>
#include <scripting/PluginHost.h>

#include <PhosphorIpc/IpcClient.h>
#include <PhosphorIpc/IpcRouter.h>

#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QScopeGuard>
#include <QTest>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>

#include <cmath>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

using namespace Phosphor;

namespace {

std::unique_ptr<Compositor> makeHeadlessCompositor()
{
    auto comp = std::make_unique<Compositor>();
    std::vector<OutputSpec> specs;
    OutputSpec primary;
    primary.name = "HEADLESS-1";
    primary.width = 1280;
    primary.height = 720;
    primary.scale = 1.0;
    specs.push_back(primary);
    auto backend = std::make_unique<HeadlessBackend>(std::move(specs));
    if (!comp->init(std::move(backend))) {
        return nullptr;
    }
    return comp;
}

} // namespace

class Phase13dScriptingTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void cleanupTestCase();
    void sandboxAndPreludeEnforcement();
    void discoveryMetadataAndExamplePlugin();
    void lifecycleEventsAndActionExecution();
    void reentrancyAndSessionLockGuards();
    void strictActionValidationRejectsMalformedOutputs();
    void watchdogTimeoutAndAutoDisable();
    void memoryCapEnforcementAndAutoDisable();
    void configParsingAndInvalidFallbacks();
    void configReloadPreservesPluginsOnError();
    void ipcTargetRoundTrip();
    void ws106HooksAndDeclarativeActions();

private:
    QTemporaryDir m_runtimeDir;
    std::vector<std::pair<QByteArray, std::optional<QByteArray>>> m_savedEnv;
};

void Phase13dScriptingTest::initTestCase()
{
    QVERIFY(m_runtimeDir.isValid());
    auto setIsolatedEnv = [&](const char* name, const QString& path) {
        QByteArray key(name);
        if (qEnvironmentVariableIsSet(name)) {
            m_savedEnv.emplace_back(key, qgetenv(name));
        } else {
            m_savedEnv.emplace_back(key, std::nullopt);
        }
        QVERIFY(QDir().mkpath(path));
        qputenv(name, path.toUtf8());
    };
    setIsolatedEnv("XDG_RUNTIME_DIR", m_runtimeDir.filePath(QStringLiteral("run")));
    setIsolatedEnv("HOME", m_runtimeDir.filePath(QStringLiteral("home")));
    setIsolatedEnv("XDG_CONFIG_HOME", m_runtimeDir.filePath(QStringLiteral("config")));
    setIsolatedEnv("XDG_CACHE_HOME", m_runtimeDir.filePath(QStringLiteral("cache")));
    setIsolatedEnv("XDG_DATA_HOME", m_runtimeDir.filePath(QStringLiteral("data")));
    setIsolatedEnv("XDG_STATE_HOME", m_runtimeDir.filePath(QStringLiteral("state")));
}

void Phase13dScriptingTest::cleanupTestCase()
{
    for (const auto& [key, value] : m_savedEnv) {
        if (value.has_value()) {
            qputenv(key.constData(), *value);
        } else {
            qunsetenv(key.constData());
        }
    }
    m_savedEnv.clear();
}

void Phase13dScriptingTest::sandboxAndPreludeEnforcement()
{
    auto comp = makeHeadlessCompositor();
    QVERIFY(comp != nullptr);
    PluginHost host(comp.get());

    // Empty source and invalid plugin IDs are rejected.
    QString err;
    QVERIFY(!host.loadPluginSource(QStringLiteral("empty"), QByteArray{}, {}, &err));
    QVERIFY(!err.isEmpty());

    QVERIFY(!host.loadPluginSource(QStringLiteral("bad/id"), QByteArrayLiteral("return {}"), {}, &err));
    QVERIFY(!err.isEmpty());

    // Explicit module ID over 64 characters or non-string is rejected (never silently truncated).
    const QByteArray longIdScript =
        QByteArrayLiteral("return { id = \"") + QByteArray(PluginHost::kMaxPluginIdLen + 1, 'a') + "\" }";
    QVERIFY(!host.loadPluginSource(QStringLiteral("short_fallback"), longIdScript, {}, &err));
    QVERIFY(!err.isEmpty());

    QVERIFY(!host.loadPluginSource(QStringLiteral("num_id"), QByteArrayLiteral("return { id = 123 }"), {}, &err));
    QVERIFY(!err.isEmpty());

    // Oversized source is rejected before compiling.
    const QByteArray huge(static_cast<qsizetype>(PluginHost::kMaxScriptSizeBytes) + 16, ' ');
    QVERIFY(!host.loadPluginSource(QStringLiteral("huge"), huge, {}, &err));
    QVERIFY(!err.isEmpty());

    // Sandbox prevents mutating globals/phosphor prelude and hides io/os/debug.
    const QByteArray sandboxProbe = QByteArrayLiteral(R"luau(
local plugin = {
    id = "test.sandbox",
    name = "Sandbox Probe",
    version = "1.0.0",
}

function plugin.onAction(name, _args, _ctx)
    if name == "check" then
        local mutatePreludeOk = pcall(function()
            phosphor.injected = true
        end)
        local mutateGlobalOk = pcall(function()
            _G.escaped = 123
        end)
        return {
            apiVersion = phosphor.apiVersion,
            hasIo = (io ~= nil),
            hasOsExecute = (os ~= nil and os.execute ~= nil),
            hasOsGetenv = (os ~= nil and os.getenv ~= nil),
            hasLoadfile = (loadfile ~= nil),
            hasDofile = (dofile ~= nil),
            mutatePreludeOk = mutatePreludeOk,
            mutateGlobalOk = mutateGlobalOk,
        }
    end
    return nil
end

return plugin
)luau");
    QVERIFY2(host.loadPluginSource(QStringLiteral("fallback"), sandboxProbe, {}, &err), qPrintable(err));

    // Duplicate ID is rejected cleanly.
    QVERIFY(!host.loadPluginSource(QStringLiteral("dup"), sandboxProbe, {}, &err));
    QVERIFY(err.contains(QLatin1String("Duplicate")));

    const PluginInvokeResult res = host.invokeAction(QStringLiteral("test.sandbox"), QStringLiteral("check"));
    QVERIFY2(res.ok, qPrintable(res.error));
    const QVariantMap payload = res.result.toMap();
    QCOMPARE(payload.value(QStringLiteral("apiVersion")).toInt(), 2);
    QCOMPARE(payload.value(QStringLiteral("hasIo")).toBool(), false);
    QCOMPARE(payload.value(QStringLiteral("hasOsExecute")).toBool(), false);
    QCOMPARE(payload.value(QStringLiteral("hasOsGetenv")).toBool(), false);
    QCOMPARE(payload.value(QStringLiteral("hasLoadfile")).toBool(), false);
    QCOMPARE(payload.value(QStringLiteral("hasDofile")).toBool(), false);
    QCOMPARE(payload.value(QStringLiteral("mutatePreludeOk")).toBool(), false);
    QCOMPARE(payload.value(QStringLiteral("mutateGlobalOk")).toBool(), false);
}

void Phase13dScriptingTest::discoveryMetadataAndExamplePlugin()
{
    auto comp = makeHeadlessCompositor();
    QVERIFY(comp != nullptr);
    PluginHost host(comp.get());

    QSignalSpy logSpy(&host, &PluginHost::logMessage);

    PluginsConfig cfg;
    cfg.enabled = true;
    cfg.paths = QStringList{QStringLiteral(PHOSPHOR_EXAMPLES_PLUGINS_DIR)};
    host.applyConfig(cfg);

    QVERIFY(host.hasPlugin(QStringLiteral("example.window-logger")));
    const QList<PluginInfo> list = host.plugins();
    QCOMPARE(list.size(), 1);
    const PluginInfo& info = list.first();
    QCOMPARE(info.id, QStringLiteral("example.window-logger"));
    QCOMPARE(info.name, QStringLiteral("Window Logger"));
    QCOMPARE(info.version, QStringLiteral("1.0.0"));
    QVERIFY(info.enabled);
    QVERIFY(info.hooks.contains(QStringLiteral("onLoad")));
    QVERIFY(info.hooks.contains(QStringLiteral("onWindowCreated")));
    QVERIFY(info.hooks.contains(QStringLiteral("onAction")));
    QVERIFY(logSpy.count() >= 1);

    // Invoke custom action from the bundled example plugin.
    const PluginInvokeResult res =
        host.invokeAction(QStringLiteral("example.window-logger"), QStringLiteral("toggle-zoom"),
                          QVariantMap{{QStringLiteral("factor"), 2.5}});
    QVERIFY2(res.ok, qPrintable(res.error));
    QCOMPARE(res.appliedActions, 2);
    QCOMPARE(res.rejectedActions, 0);
    QVERIFY(std::abs(comp->accessibilityState().zoomFactor - 2.5f) < 0.01f);

    // Second toggle resets zoom back to 1.0.
    const PluginInvokeResult res2 =
        host.invokeAction(QStringLiteral("example.window-logger"), QStringLiteral("toggle-zoom"));
    QVERIFY(res2.ok);
    QVERIFY(std::abs(comp->accessibilityState().zoomFactor - 1.0f) < 0.01f);

    // Disabled list keeps plugin loaded in disabled state.
    cfg.disabled = QStringList{QStringLiteral("example.window-logger")};
    host.applyConfig(cfg);
    QVERIFY(host.hasPlugin(QStringLiteral("example.window-logger")));
    QCOMPARE(host.plugins().first().enabled, false);
    const PluginInvokeResult disabledInvoke =
        host.invokeAction(QStringLiteral("example.window-logger"), QStringLiteral("toggle-zoom"));
    QVERIFY(!disabledInvoke.ok);
}

void Phase13dScriptingTest::lifecycleEventsAndActionExecution()
{
    auto comp = makeHeadlessCompositor();
    QVERIFY(comp != nullptr);
    const WorkspaceId ws2 = comp->createWorkspace("Code");
    QVERIFY(ws2.isValid());

    PluginHost host(comp.get());

    const QByteArray script = QByteArrayLiteral(R"luau(
local events = {}
local plugin = {
    id = "test.lifecycle",
    name = "Lifecycle Tracker",
    version = "1.0.0",
}

function plugin.onWindowCreated(win, _ctx)
    table.insert(events, "created:" .. win.appId)
    return {
        phosphor.setWindowGeometry(win.id, 100, 120, 640, 480),
        phosphor.setWindowFloating(win.id, true),
        phosphor.setWindowShaded(win.id, true),
    }
end

function plugin.onWindowFocused(win, _ctx)
    table.insert(events, "focused:" .. tostring(win.id or ""))
    return nil
end

function plugin.onWindowMetadataChanged(win, _ctx)
    table.insert(events, "meta:" .. win.title)
    return nil
end

function plugin.onWindowClosed(win, _ctx)
    table.insert(events, "closed:" .. win.appId)
    return nil
end

function plugin.onWorkspaceChanged(ws, _ctx)
    table.insert(events, "ws:" .. tostring(ws.number))
    return nil
end

function plugin.onOutputAdded(out, _ctx)
    table.insert(events, "out+:" .. out.name)
    return nil
end

function plugin.onOutputRemoved(out, _ctx)
    table.insert(events, "out-:" .. out.name)
    return nil
end

function plugin.onAction(name, args, _ctx)
    if name == "events" then
        return events
    elseif name == "move-and-switch" then
        return {
            phosphor.moveWindowToWorkspace(args.windowId, 2),
            phosphor.switchWorkspace(2),
            phosphor.setOverview(true),
            phosphor.setZoom(1.75),
            phosphor.setInvertColors(true),
            phosphor.setGrayscale(true),
        }
    end
    return nil
end

return plugin
)luau");

    QString err;
    QVERIFY2(host.loadPluginSource(QStringLiteral("lifecycle"), script, {}, &err), qPrintable(err));

    // Create and map an XWayland view to drive window lifecycle hooks deterministically.
    const ViewId viewId =
        comp->createXwaylandView(SurfaceId{}, RectI{0, 0, 400, 300}, "Terminal", "org.example.term", ViewSizeHints{});
    QVERIFY(viewId.isValid());
    comp->setXwaylandViewMapped(viewId, true);

    const ViewHot* vh = comp->views().hot(viewId);
    const ViewCold* vc = comp->views().cold(viewId);
    QVERIFY(vh != nullptr && vc != nullptr);
    QCOMPARE(vh->geometry.x, 100);
    QCOMPARE(vh->geometry.y, 120);
    QCOMPARE(vh->geometry.width, 640);
    QCOMPARE(vh->geometry.height, 480);
    QCOMPARE(vh->floating, true);
    QCOMPARE(vh->shaded, true);

    comp->updateXwaylandViewMetadata(viewId, "Renamed Title", "org.example.term", ViewSizeHints{});

    // Execute workspace, overview, and accessibility actions via onAction.
    const PluginInvokeResult moveRes =
        host.invokeAction(QStringLiteral("test.lifecycle"), QStringLiteral("move-and-switch"),
                          QVariantMap{{QStringLiteral("windowId"), QString::fromStdString(vc->stableId)}});
    QVERIFY2(moveRes.ok, qPrintable(moveRes.error));
    QCOMPARE(moveRes.appliedActions, 6);
    QCOMPARE(moveRes.rejectedActions, 0);
    QCOMPARE(comp->activeWorkspace(), ws2);
    QCOMPARE(comp->views().hot(viewId)->workspace, ws2);
    QCOMPARE(comp->isWorkspaceOverview(), true);
    QVERIFY(std::abs(comp->accessibilityState().zoomFactor - 1.75f) < 0.01f);
    QCOMPARE(comp->accessibilityState().invertColors, true);
    QCOMPARE(comp->accessibilityState().grayscale, true);

    // Focus and unfocus exercise onWindowFocused with both a window snapshot and empty `{}`.
    const QString viewStableId = QString::fromStdString(vc->stableId);
    comp->focusView(ViewId{});
    comp->focusView(viewId);

    // Output add/remove hooks.
    OutputSpec extraSpec;
    extraSpec.name = "HEADLESS-2";
    extraSpec.width = 800;
    extraSpec.height = 600;
    extraSpec.x = 1280;
    extraSpec.y = 0;
    const OutputId extraOut = comp->addOutput(extraSpec);
    QVERIFY(extraOut.isValid());
    QVERIFY(comp->removeOutput(extraOut));

    // Close/destroy view fires onWindowClosed exactly once.
    comp->destroyXwaylandView(viewId);

    const PluginInvokeResult evRes = host.invokeAction(QStringLiteral("test.lifecycle"), QStringLiteral("events"));
    QVERIFY(evRes.ok);
    const QVariantList recorded = evRes.result.toList();
    QStringList evStrings;
    for (const QVariant& v : recorded) {
        evStrings.append(v.toString());
    }
    QVERIFY2(evStrings.contains(QStringLiteral("created:org.example.term")),
             qPrintable(evStrings.join(QLatin1Char(','))));
    QVERIFY(evStrings.contains(QStringLiteral("focused:") + viewStableId));
    QVERIFY(evStrings.contains(QStringLiteral("focused:")));
    QVERIFY(evStrings.contains(QStringLiteral("meta:Renamed Title")));
    QVERIFY(evStrings.contains(QStringLiteral("out+:HEADLESS-2")));
    QVERIFY(evStrings.contains(QStringLiteral("out-:HEADLESS-2")));
    QCOMPARE(evStrings.count(QStringLiteral("closed:org.example.term")), 1);
}

void Phase13dScriptingTest::reentrancyAndSessionLockGuards()
{
    auto comp = makeHeadlessCompositor();
    QVERIFY(comp != nullptr);
    const WorkspaceId ws2 = comp->createWorkspace("Two");
    QVERIFY(ws2.isValid());

    PluginHost host(comp.get());

    const QByteArray script = QByteArrayLiteral(R"luau(
local wsCalls = 0
local plugin = {
    id = "test.guards",
}

function plugin.onWorkspaceChanged(ws, _ctx)
    wsCalls += 1
    -- Attempt to bounce back to workspace 1. Reentrancy guard prevents a loop.
    if ws.number == 2 then
        return phosphor.switchWorkspace(1)
    end
    return nil
end

function plugin.onAction(name, _args, _ctx)
    if name == "count" then
        return wsCalls
    elseif name == "locked-test" then
        return {
            phosphor.log("allowed while locked"),
            phosphor.setZoom(3.0),
            phosphor.setOverview(true),
        }
    end
    return nil
end

return plugin
)luau");

    QString err;
    QVERIFY2(host.loadPluginSource(QStringLiteral("guards"), script, {}, &err), qPrintable(err));

    // Switch to ws2 -> plugin switches back to ws1 once, without recursing.
    QVERIFY(comp->activateWorkspace(ws2));
    const PluginInvokeResult countRes = host.invokeAction(QStringLiteral("test.guards"), QStringLiteral("count"));
    QVERIFY(countRes.ok);
    QCOMPARE(countRes.result.toInt(), 1);
    QCOMPARE(comp->workspaces().hot(comp->activeWorkspace())->number, 1u);

    // Session lock blocks mutating actions while allowing log.
    comp->setSessionLocked(true);
    QSignalSpy logSpy(&host, &PluginHost::logMessage);
    const PluginInvokeResult lockRes = host.invokeAction(QStringLiteral("test.guards"), QStringLiteral("locked-test"));
    QVERIFY(lockRes.ok);
    QCOMPARE(lockRes.appliedActions, 1);
    QCOMPARE(lockRes.rejectedActions, 2);
    QCOMPARE(logSpy.count(), 1);
    QVERIFY(std::abs(comp->accessibilityState().zoomFactor - 1.0f) < 0.01f);
    QCOMPARE(comp->isWorkspaceOverview(), false);

    // Actions targeting a closing or unmapped view are rejected safely.
    comp->setSessionLocked(false);
    const QByteArray closingScript = QByteArrayLiteral(R"luau(
local plugin = { id = "test.closing" }
function plugin.onWindowClosed(win, _ctx)
    return {
        phosphor.focusWindow(win.id),
        phosphor.setWindowGeometry(win.id, 50, 50, 400, 300),
    }
end
function plugin.onAction(name, args, _ctx)
    if name == "focus-unmapped" then
        return phosphor.focusWindow(args.winId)
    end
    return nil
end
return plugin
)luau");
    QVERIFY2(host.loadPluginSource(QStringLiteral("closing"), closingScript, {}, &err), qPrintable(err));

    const ViewId unmappedView =
        comp->createXwaylandView(SurfaceId{}, RectI{0, 0, 200, 200}, "Hidden", "app.hidden", ViewSizeHints{});
    const QString unmappedId = QString::fromStdString(comp->views().cold(unmappedView)->stableId);
    const PluginInvokeResult unmappedFocusRes =
        host.invokeAction(QStringLiteral("test.closing"), QStringLiteral("focus-unmapped"),
                          QVariantMap{{QStringLiteral("winId"), unmappedId}});
    QVERIFY(unmappedFocusRes.ok);
    QCOMPARE(unmappedFocusRes.appliedActions, 0);
    QCOMPARE(unmappedFocusRes.rejectedActions, 1);

    comp->setXwaylandViewMapped(unmappedView, true);
    comp->destroyXwaylandView(unmappedView);
    QVERIFY(!comp->activeView().isValid());
    bool foundClosing = false;
    for (const PluginInfo& info : host.plugins()) {
        if (info.id == QLatin1String("test.closing")) {
            foundClosing = true;
            QVERIFY(info.rejectedActionCount >= 3);
        }
    }
    QVERIFY(foundClosing);
}

void Phase13dScriptingTest::strictActionValidationRejectsMalformedOutputs()
{
    auto comp = makeHeadlessCompositor();
    QVERIFY(comp != nullptr);
    const ViewId viewId =
        comp->createXwaylandView(SurfaceId{}, RectI{10, 20, 300, 200}, "Win", "app.valid", ViewSizeHints{});
    comp->setXwaylandViewMapped(viewId, true);
    const QString winId = QString::fromStdString(comp->views().cold(viewId)->stableId);

    PluginHost host(comp.get());

    const QByteArray script = QByteArrayLiteral(R"luau(
local plugin = { id = "test.invalid" }

function plugin.onAction(name, args, _ctx)
    if name == "malformed" then
        return {
            "not-a-table",
            { type = "unknownAction" },
            { type = "setZoom", factor = 0 / 0 },
            { type = "setZoom", factor = 1 / 0 },
            { type = "setZoom", factor = 0.5 },
            { type = "setZoom", factor = 99.0 },
            { type = "setZoom", factor = true },
            { type = "setOverview", active = 1 },
            { type = "setWindowGeometry", windowId = args.winId, x = 1.5, y = 0, width = 100, height = 100 },
            { type = "setWindowGeometry", windowId = args.winId, x = 0, y = 0, width = 0, height = 100 },
            { type = "setWindowGeometry", windowId = args.winId, x = 0, y = 0, width = 50000, height = 100 },
            { type = "focusWindow", windowId = "nonexistent-window" },
            { type = "switchWorkspace", workspace = 9999 },
        }
    elseif name == "empty-table" then
        return {}
    elseif name == "empty-entry" then
        return { {} }
    elseif name == "overflow" then
        local many = {}
        for i = 1, 80 do
            table.insert(many, phosphor.log("entry " .. tostring(i)))
        end
        return many
    end
    return nil
end

return plugin
)luau");

    QString err;
    QVERIFY2(host.loadPluginSource(QStringLiteral("invalid"), script, {}, &err), qPrintable(err));

    const PluginInvokeResult badRes = host.invokeAction(QStringLiteral("test.invalid"), QStringLiteral("malformed"),
                                                        QVariantMap{{QStringLiteral("winId"), winId}});
    QVERIFY(badRes.ok);
    QCOMPARE(badRes.appliedActions, 0);
    QCOMPARE(badRes.rejectedActions, 13);
    // Compositor state stays untouched.
    QVERIFY(std::abs(comp->accessibilityState().zoomFactor - 1.0f) < 0.01f);
    QCOMPARE(comp->isWorkspaceOverview(), false);
    QCOMPARE(comp->views().hot(viewId)->geometry, (RectI{10, 20, 300, 200}));

    // Empty Luau table `{}` is a valid empty action list (0 applied, 0 rejected).
    const PluginInvokeResult emptyRes =
        host.invokeAction(QStringLiteral("test.invalid"), QStringLiteral("empty-table"));
    QVERIFY(emptyRes.ok);
    QCOMPARE(emptyRes.appliedActions, 0);
    QCOMPARE(emptyRes.rejectedActions, 0);

    // An empty table element inside a list `{ {} }` is still rejected.
    const PluginInvokeResult emptyEntryRes =
        host.invokeAction(QStringLiteral("test.invalid"), QStringLiteral("empty-entry"));
    QVERIFY(emptyEntryRes.ok);
    QCOMPARE(emptyEntryRes.appliedActions, 0);
    QCOMPARE(emptyEntryRes.rejectedActions, 1);

    // Oversized action list (>64) truncates and rejects the excess.
    const PluginInvokeResult overRes = host.invokeAction(QStringLiteral("test.invalid"), QStringLiteral("overflow"));
    QVERIFY(overRes.ok);
    QCOMPARE(overRes.appliedActions, PluginHost::kMaxActionsPerCall);
    QCOMPARE(overRes.rejectedActions, 80 - PluginHost::kMaxActionsPerCall);
}

void Phase13dScriptingTest::watchdogTimeoutAndAutoDisable()
{
    auto comp = makeHeadlessCompositor();
    QVERIFY(comp != nullptr);
    PluginHost host(comp.get());

    PluginsConfig cfg;
    cfg.enabled = true;
    cfg.timeoutMs = 30;
    host.applyConfig(cfg);

    const QByteArray infiniteLoop = QByteArrayLiteral(R"luau(
local plugin = { id = "test.spin" }
function plugin.onAction(name, _args, _ctx)
    if name == "spin" then
        while true do end
    end
    return nil
end
return plugin
)luau");

    QString err;
    QVERIFY2(host.loadPluginSource(QStringLiteral("spin"), infiniteLoop, {}, &err), qPrintable(err));

    for (std::uint32_t i = 0; i < PluginHost::kMaxConsecutiveTimeouts; ++i) {
        const PluginInvokeResult r = host.invokeAction(QStringLiteral("test.spin"), QStringLiteral("spin"));
        QVERIFY(!r.ok);
    }

    const QList<PluginInfo> list = host.plugins();
    QCOMPARE(list.size(), 1);
    QCOMPARE(list.first().timeoutCount, static_cast<std::uint64_t>(PluginHost::kMaxConsecutiveTimeouts));
    QCOMPARE(list.first().enabled, false);
    QCOMPARE(list.first().autoDisabled, true);

    // Subsequent calls are rejected while auto-disabled.
    const PluginInvokeResult blocked = host.invokeAction(QStringLiteral("test.spin"), QStringLiteral("spin"));
    QVERIFY(!blocked.ok);

    // Manual re-enable clears autoDisabled and consecutiveTimeouts.
    QVERIFY(host.enablePlugin(QStringLiteral("test.spin"), &err));
    QCOMPARE(host.plugins().first().enabled, true);
    QCOMPARE(host.plugins().first().autoDisabled, false);
}

void Phase13dScriptingTest::memoryCapEnforcementAndAutoDisable()
{
    auto comp = makeHeadlessCompositor();
    QVERIFY(comp != nullptr);
    PluginHost host(comp.get());

    PluginsConfig cfg;
    cfg.enabled = true;
    cfg.timeoutMs = 1000;
    cfg.memoryCapMiB = 4;
    host.applyConfig(cfg);

    const QByteArray memHog = QByteArrayLiteral(R"luau(
local plugin = { id = "test.oom" }
function plugin.onAction(_name, _args, _ctx)
    local chunks = {}
    local block = string.rep("x", 65536)
    for i = 1, 256 do
        chunks[i] = block .. tostring(i)
    end
    return nil
end
return plugin
)luau");

    QString err;
    QVERIFY2(host.loadPluginSource(QStringLiteral("oom"), memHog, {}, &err), qPrintable(err));

    const PluginInvokeResult r = host.invokeAction(QStringLiteral("test.oom"), QStringLiteral("alloc"));
    QVERIFY(!r.ok);
    QCOMPARE(host.plugins().first().enabled, false);
    QCOMPARE(host.plugins().first().autoDisabled, true);
    QVERIFY(host.plugins().first().peakMemoryBytes > 0);

    // A plugin that exhausts memory during onLoad fails enablePlugin() and stays disabled.
    const QByteArray oomOnLoad = QByteArrayLiteral(R"luau(
local plugin = { id = "test.oom.onload" }
function plugin.onLoad(_ctx)
    local chunks = {}
    local block = string.rep("y", 65536)
    for i = 1, 256 do
        chunks[i] = block .. tostring(i)
    end
    return nil
end
return plugin
)luau");
    cfg.disabled = QStringList{QStringLiteral("test.oom.onload")};
    host.applyConfig(cfg);
    QVERIFY2(host.loadPluginSource(QStringLiteral("oom_onload"), oomOnLoad, {}, &err), qPrintable(err));
    QVERIFY(!host.enablePlugin(QStringLiteral("test.oom.onload"), &err));
    QVERIFY(!err.isEmpty());
    QCOMPARE(host.plugins().first().enabled, false);
    QCOMPARE(host.plugins().first().autoDisabled, true);
}

void Phase13dScriptingTest::configParsingAndInvalidFallbacks()
{
    QTemporaryDir tmpDir;
    QVERIFY(tmpDir.isValid());
    const QString cfgPath = tmpDir.filePath(QStringLiteral("config.json"));

    // A number out of its range has the default at the start.
    {
        QFile f(cfgPath);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(R"json({
            "plugins": {
                "enabled": false,
                "paths": ["/tmp/p1", "/tmp/p2", "/tmp/p1/"],
                "disabled": ["foo.bar"],
                "timeoutMs": 99999,
                "memoryCapMiB": 0
            }
        })json");
    }

    PhosphorConfigManager mgr(cfgPath);
    QVERIFY(mgr.reload());
    QCOMPARE(mgr.data().plugins.enabled, false);
    QCOMPARE(mgr.data().plugins.paths, (QStringList{QStringLiteral("/tmp/p1"), QStringLiteral("/tmp/p2")}));
    QCOMPARE(mgr.data().plugins.disabled, (QStringList{QStringLiteral("foo.bar")}));
    QCOMPARE(mgr.data().plugins.timeoutMs, PluginsConfig::kDefaultTimeoutMs);
    QCOMPARE(mgr.data().plugins.memoryCapMiB, PluginsConfig::kDefaultMemoryCapMiB);

    const QVariantMap serialized = mgr.toVariantMap().value(QStringLiteral("plugins")).toMap();
    QCOMPARE(serialized.value(QStringLiteral("enabled")).toBool(), false);
    QCOMPARE(serialized.value(QStringLiteral("timeoutMs")).toInt(), PluginsConfig::kDefaultTimeoutMs);
    QCOMPARE(serialized.value(QStringLiteral("memoryCapMiB")).toInt(), PluginsConfig::kDefaultMemoryCapMiB);

    // A wrong value keeps the one from before.
    {
        QFile f(cfgPath);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(R"json({
            "plugins": {
                "enabled": "yes",
                "paths": "not-an-array",
                "disabled": 42,
                "timeoutMs": "fast",
                "memoryCapMiB": true
            }
        })json");
    }
    QVERIFY(mgr.reload());
    QCOMPARE(mgr.data().plugins.enabled, false);
    QCOMPARE(mgr.data().plugins.paths, (QStringList{QStringLiteral("/tmp/p1"), QStringLiteral("/tmp/p2")}));
    QCOMPARE(mgr.data().plugins.disabled, (QStringList{QStringLiteral("foo.bar")}));
    QCOMPARE(mgr.data().plugins.timeoutMs, PluginsConfig::kDefaultTimeoutMs);
    QCOMPARE(mgr.data().plugins.memoryCapMiB, PluginsConfig::kDefaultMemoryCapMiB);
}

void Phase13dScriptingTest::configReloadPreservesPluginsOnError()
{
    auto comp = makeHeadlessCompositor();
    QVERIFY(comp != nullptr);

    QTemporaryDir tmpDir;
    QVERIFY(tmpDir.isValid());
    const QString pluginDir = tmpDir.filePath(QStringLiteral("plugins"));
    QVERIFY(QDir().mkpath(pluginDir));
    const QString cfgPath = tmpDir.filePath(QStringLiteral("config.json"));

    {
        QFile f(QDir(pluginDir).filePath(QStringLiteral("counter.luau")));
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(R"luau(
local count = 0
local plugin = { id = "test.counter" }
function plugin.onAction(name, _args, _ctx)
    if name == "inc" then
        count += 1
        return count
    end
    return nil
end
return plugin
)luau");
    }

    {
        QFile f(cfgPath);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QJsonObject root{
            {QStringLiteral("plugins"),
             QJsonObject{{QStringLiteral("enabled"), true}, {QStringLiteral("paths"), QJsonArray{pluginDir}}}}};
        f.write(QJsonDocument(root).toJson());
    }

    PhosphorConfigManager mgr(cfgPath);
    QVERIFY(mgr.reload());
    PluginHost host(comp.get());
    host.applyConfig(mgr.data().plugins);

    PhosphorIpc::IpcRouter router;
    ConfigIpcTarget configTarget(&mgr, comp.get(), nullptr, nullptr, &router);
    configTarget.setPluginHost(&host);

    const PluginInvokeResult firstInc = host.invokeAction(QStringLiteral("test.counter"), QStringLiteral("inc"));
    QVERIFY(firstInc.ok);
    QCOMPARE(firstInc.result.toInt(), 1);

    // Corrupt JSON on disk: config.reload fails and MUST keep the running plugin VM intact.
    {
        QFile f(cfgPath);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write("{ invalid json");
    }
    const QVariantMap failedReload = configTarget.reload();
    QCOMPARE(failedReload.value(QStringLiteral("ok")).toBool(), false);

    const PluginInvokeResult secondInc = host.invokeAction(QStringLiteral("test.counter"), QStringLiteral("inc"));
    QVERIFY(secondInc.ok);
    QCOMPARE(secondInc.result.toInt(), 2);

    // Valid reload updates plugin configuration and emits plugins.changed before config.reloaded.
    {
        QFile f(cfgPath);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QJsonObject root{{QStringLiteral("plugins"), QJsonObject{{QStringLiteral("enabled"), false}}}};
        f.write(QJsonDocument(root).toJson());
    }
    QStringList eventOrder;
    QObject::connect(&host, &PluginHost::changed, this, [&eventOrder]() {
        eventOrder.append(QStringLiteral("plugins.changed"));
    });
    QObject::connect(&configTarget, &ConfigIpcTarget::reloaded, this, [&eventOrder](const QVariantMap&) {
        eventOrder.append(QStringLiteral("config.reloaded"));
    });
    const QVariantMap okReload = configTarget.reload();
    QCOMPARE(okReload.value(QStringLiteral("ok")).toBool(), true);
    QCOMPARE(host.plugins().size(), 0);
    QCOMPARE(eventOrder, (QStringList{QStringLiteral("plugins.changed"), QStringLiteral("config.reloaded")}));
}

void Phase13dScriptingTest::ipcTargetRoundTrip()
{
    auto comp = makeHeadlessCompositor();
    QVERIFY(comp != nullptr);

    QTemporaryDir tmpDir;
    QVERIFY(tmpDir.isValid());
    const QString pluginDir = tmpDir.filePath(QStringLiteral("plugins"));
    QVERIFY(QDir().mkpath(pluginDir));

    {
        QFile f(QDir(pluginDir).filePath(QStringLiteral("ipc_demo.luau")));
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(R"luau(
local plugin = {
    id = "demo.ipc",
    name = "IPC Demo",
    version = "0.2.0",
}
function plugin.onAction(name, args, _ctx)
    if name == "zoom" then
        return phosphor.setZoom(args.factor or 2.0)
    end
    return nil
end
return plugin
)luau");
    }

    PluginHost host(comp.get());
    PluginsConfig cfg;
    cfg.enabled = true;
    cfg.paths = QStringList{pluginDir};
    host.applyConfig(cfg);

    PhosphorIpc::IpcRouter router;
    PluginsIpcTarget target(&host, &router);
    QVERIFY(router.registerTarget(QStringLiteral("plugins"), &target));

    const QString sockPath = tmpDir.filePath(QStringLiteral("phosphor-ipc.sock"));
    QVERIFY(router.start(sockPath));

    PhosphorIpc::IpcClient client;
    QSignalSpy connectedSpy(&client, &PhosphorIpc::IpcClient::connected);
    QVERIFY(client.connectToServer(sockPath));
    QTRY_COMPARE_WITH_TIMEOUT(connectedSpy.count(), 1, 2000);

    auto call = [&](const QString& verb, const QJsonArray& args = {}) -> std::optional<PhosphorIpc::IpcReply> {
        PhosphorIpc::IpcReply reply;
        bool done = false;
        QEventLoop loop;
        QTimer timer;
        timer.setSingleShot(true);
        QObject::connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);
        timer.start(2000);
        client.call(QStringLiteral("plugins"), verb, args, [&](const PhosphorIpc::IpcReply& r) {
            reply = r;
            done = true;
            loop.quit();
        });
        if (!done) {
            loop.exec();
        }
        if (!done) {
            return std::nullopt;
        }
        return reply;
    };

    const auto statusRes = call(QStringLiteral("status"));
    QVERIFY(statusRes.has_value());
    QVERIFY2(!statusRes->isError(), qPrintable(statusRes->errorMessage));
    const QVariantMap statusMap = statusRes->result.toObject().toVariantMap();
    QCOMPARE(statusMap.value(QStringLiteral("pluginCount")).toInt(), 1);
    QCOMPARE(statusMap.value(QStringLiteral("enabledCount")).toInt(), 1);

    const auto listRes = call(QStringLiteral("list"));
    QVERIFY(listRes.has_value());
    QVERIFY(!listRes->isError());
    const QJsonArray listArr = listRes->result.toArray();
    QCOMPARE(listArr.size(), 1);
    QCOMPARE(listArr.first().toObject().value(QLatin1String("id")).toString(), QStringLiteral("demo.ipc"));

    const auto invokeRes = call(
        QStringLiteral("invoke"),
        QJsonArray{QStringLiteral("demo.ipc"), QStringLiteral("zoom"), QJsonObject{{QStringLiteral("factor"), 2.25}}});
    QVERIFY(invokeRes.has_value());
    QVERIFY2(!invokeRes->isError(), qPrintable(invokeRes->errorMessage));
    QCOMPARE(invokeRes->result.toObject().value(QLatin1String("appliedActions")).toInt(), 1);
    QVERIFY(std::abs(comp->accessibilityState().zoomFactor - 2.25f) < 0.01f);

    const auto disRes = call(QStringLiteral("disable"), QJsonArray{QStringLiteral("demo.ipc")});
    QVERIFY(disRes.has_value());
    QVERIFY(!disRes->isError());
    QCOMPARE(disRes->result.toBool(), true);

    const auto blockedInvoke =
        call(QStringLiteral("invoke"), QJsonArray{QStringLiteral("demo.ipc"), QStringLiteral("zoom"), QJsonObject{}});
    QVERIFY(blockedInvoke.has_value());
    QVERIFY(blockedInvoke->isError());

    const auto enRes = call(QStringLiteral("enable"), QJsonArray{QStringLiteral("demo.ipc")});
    QVERIFY(enRes.has_value());
    QVERIFY(!enRes->isError());
    QCOMPARE(enRes->result.toBool(), true);

    const auto reloadRes = call(QStringLiteral("reload"));
    QVERIFY(reloadRes.has_value());
    QVERIFY(!reloadRes->isError());
    QCOMPARE(reloadRes->result.toObject().value(QLatin1String("pluginCount")).toInt(), 1);

    const auto unknownEnable = call(QStringLiteral("enable"), QJsonArray{QStringLiteral("no.such.plugin")});
    QVERIFY(unknownEnable.has_value());
    QVERIFY(unknownEnable->isError());

    client.close();
    router.stop();
    router.unregisterTarget(QStringLiteral("plugins"), &target);
}

void Phase13dScriptingTest::ws106HooksAndDeclarativeActions()
{
    auto comp = makeHeadlessCompositor();
    QVERIFY(comp != nullptr);

    const OutputId out1 = comp->outputs().ids().front();
    const WorkspaceId ws1 = comp->activeWorkspace();

    PluginHost host(comp.get());
    host.setPartsProvider([](WorkspaceId) {
        return QVariantList{QVariantMap{{QStringLiteral("id"), QStringLiteral("OUT-1/vs:0")},
                                        {QStringLiteral("layoutMode"), QStringLiteral("off")}}};
    });
    PluginsConfig cfg;
    cfg.enabled = true;
    host.applyConfig(cfg);

    QString err;
    const QByteArray script = R"luau(
local plugin = {
    id = "ws106.hooks",
    name = "WS106 Hooks",
    version = "1.0.0",
}

local seen = {
    outputProfile = 0,
    tagChanged = 0,
    tabGroup = 0,
    scratchpad = 0,
    ruleMatch = 0,
    lastScratchpad = "",
    ruleMatchedShielded = false,
}

function plugin.onOutputProfileChanged(_out, _ctx)
    seen.outputProfile += 1
    return {}
end

function plugin.onTagChanged(info, _ctx)
    seen.tagChanged += 1
    return {}
end

function plugin.onTabGroupChanged(groups, _ctx)
    seen.tabGroup += 1
    return {}
end

function plugin.onScratchpadChanged(info, _ctx)
    seen.scratchpad += 1
    seen.lastScratchpad = info.name or ""
    return {}
end

function plugin.onWindowRuleMatch(win, _ctx)
    seen.ruleMatch += 1
    if win.appId == "org.test.Shielded" then
        seen.ruleMatchedShielded = true
    end
    if win.appId == "org.secret.Vault" or win.title == "RenamedVault" then
        return {
            phosphor.addWindowTag(win.id, "vault"),
            phosphor.setWindowPrivate(win.id, true),
        }
    end
    return {}
end

function plugin.onAction(name, args, ctx)
    if name == "stats" then
        local spWs = 0
        if #ctx.compositor.scratchpads > 0 then
            spWs = ctx.compositor.scratchpads[1].workspace
        end
        return {
            outputProfile = seen.outputProfile,
            tagChanged = seen.tagChanged,
            tabGroup = seen.tabGroup,
            scratchpad = seen.scratchpad,
            ruleMatch = seen.ruleMatch,
            ruleMatchedShielded = seen.ruleMatchedShielded,
            lastScratchpad = seen.lastScratchpad,
            wsLayoutMode = ctx.compositor.workspaces[1].layoutMode,
            wsLayoutScriptId = ctx.compositor.workspaces[1].layoutScriptId,
            wsParts = ctx.compositor.workspaces[1].parts,
            activeTagsCount = #ctx.compositor.activeTags,
            tabGroupsCount = #ctx.compositor.tabGroups,
            portalsCount = #ctx.compositor.portals,
            scratchpadsCount = #ctx.compositor.scratchpads,
            firstScratchpadWorkspace = spWs,
        }
    elseif name == "focusRight" then
        return phosphor.focusDirection("right")
    elseif name == "applyAll" then
        return {
            phosphor.setWorkspaceLayoutMode(nil, "luau", "custom/grid.luau"),
            phosphor.toggleActiveTag("vault"),
            phosphor.groupWindows(args.w1, args.w2),
            phosphor.bindScratchpad("drop", args.w2, "workspace"),
            phosphor.togglePortal(args.w1),
        }
    elseif name == "hideDrop" then
        return phosphor.hideScratchpad("drop")
    elseif name == "showDrop" then
        return phosphor.showScratchpad("drop")
    elseif name == "toggleDrop" then
        return phosphor.toggleScratchpad("drop")
    elseif name == "bindProj" then
        return phosphor.bindScratchpad("projpad", args.w2, "project", "alpha")
    elseif name == "groupTwo" then
        return phosphor.groupWindows(args.a, args.b)
    elseif name == "ungroup" then
        return {
            phosphor.ungroupWindow(args.w2),
            phosphor.removeWindowTag(args.w1, "vault"),
        }
    elseif name == "scrollMode" then
        return phosphor.setWorkspaceLayoutMode(nil, "scroll")
    elseif name == "badActions" then
        return {
            phosphor.focusDirection("sideways"),
            phosphor.setWorkspaceLayoutMode(1, "bogus"),
            phosphor.setWorkspaceLayoutMode(1, "luau", "../escape.luau"),
            phosphor.bindScratchpad("../bad", args.w1, "global"),
            phosphor.bindScratchpad("ok", args.w1, "bogus"),
            phosphor.toggleScratchpad("missing"),
        }
    end
    return nil
end

return plugin
)luau";
    QVERIFY2(host.loadPluginSource(QStringLiteral("ws106"), script, {}, &err), qPrintable(err));

    // Managed views with real surfaces trigger onWindowRuleMatch on mapping.
    auto makeMappedView = [&](const char* appId, const char* title, RectI geom) -> ViewId {
        const SurfaceId surf = comp->createSurface(nullptr);
        const ViewId vid = comp->createXwaylandView(surf, geom, title, appId, ViewSizeHints{});
        if (!vid.isValid()) {
            return {};
        }
        comp->setXwaylandViewMapped(vid, true);
        return vid;
    };

    // Surface-less view is rule-shielded and must NOT trigger onWindowRuleMatch or groupWindows.
    const ViewId vShielded = comp->createXwaylandView(SurfaceId{}, RectI{20, 450, 300, 200}, "Shielded",
                                                      "org.test.Shielded", ViewSizeHints{});
    QVERIFY(vShielded.isValid());
    comp->setXwaylandViewMapped(vShielded, true);
    const QString idShielded = QString::fromStdString(comp->views().cold(vShielded)->stableId);

    const ViewId v1 = makeMappedView("org.secret.Vault", "Vault", RectI{20, 20, 500, 400});
    const ViewId v2 = makeMappedView("org.test.Term", "Term", RectI{600, 20, 500, 400});
    QVERIFY(v1.isValid() && v2.isValid());
    const QString id1 = QString::fromStdString(comp->views().cold(v1)->stableId);
    const QString id2 = QString::fromStdString(comp->views().cold(v2)->stableId);

    // onWindowRuleMatch tagged v1 with "vault" and marked it private automatically, and ignored vShielded.
    QVERIFY(comp->isViewPrivate(v1));
    QCOMPARE(comp->viewTags(v1), std::vector<std::string>{"vault"});

    // Metadata update triggers onWindowRuleMatch on managed views too.
    comp->updateXwaylandViewMetadata(v2, "RenamedVault", "org.test.Term", ViewSizeHints{});
    QVERIFY(comp->isViewPrivate(v2));
    QVERIFY(comp->setViewPrivate(v2, false));
    QVERIFY(comp->removeViewTag(v2, "vault"));

    // groupWindows rejects rule-shielded and fullscreen views.
    const PluginInvokeResult shieldedGroupRes =
        host.invokeAction(QStringLiteral("ws106.hooks"), QStringLiteral("groupTwo"),
                          QVariantMap{{QStringLiteral("a"), id1}, {QStringLiteral("b"), idShielded}});
    QVERIFY(shieldedGroupRes.ok);
    QCOMPARE(shieldedGroupRes.appliedActions, 0);
    QCOMPARE(shieldedGroupRes.rejectedActions, 1);

    QVERIFY(comp->setViewFullscreen(v2, true));
    const PluginInvokeResult fsGroupRes =
        host.invokeAction(QStringLiteral("ws106.hooks"), QStringLiteral("groupTwo"),
                          QVariantMap{{QStringLiteral("a"), id1}, {QStringLiteral("b"), id2}});
    QVERIFY(fsGroupRes.ok);
    QCOMPARE(fsGroupRes.appliedActions, 0);
    QCOMPARE(fsGroupRes.rejectedActions, 1);
    QVERIFY(comp->setViewFullscreen(v2, false));

    // Directional focus via Luau action moves focus from v1 to v2 while both are visible and ungrouped.
    comp->focusView(v1);
    QCOMPARE(comp->activeView(), v1);
    const PluginInvokeResult focusRes = host.invokeAction(QStringLiteral("ws106.hooks"), QStringLiteral("focusRight"));
    QVERIFY2(focusRes.ok, qPrintable(focusRes.error));
    QCOMPARE(focusRes.appliedActions, 1);
    QCOMPARE(comp->activeView(), v2);

    // Trigger output profile change hook via real output scale mutation.
    QVERIFY(comp->setOutputScale(out1, 1.5));

    // Invoke applyAll declarative actions (nil workspace defaults to active workspace, scriptId validated).
    const PluginInvokeResult applyRes =
        host.invokeAction(QStringLiteral("ws106.hooks"), QStringLiteral("applyAll"),
                          QVariantMap{{QStringLiteral("w1"), id1}, {QStringLiteral("w2"), id2}});
    QVERIFY2(applyRes.ok, qPrintable(applyRes.error));
    QCOMPARE(applyRes.appliedActions, 5);
    QCOMPARE(applyRes.rejectedActions, 0);
    QCOMPARE(comp->workspaceLayoutMode(ws1), WorkspaceLayoutMode::Luau);
    QCOMPARE(comp->workspaceLayoutScriptId(ws1), std::string_view("custom/grid.luau"));
    QCOMPARE(comp->tabGroups().size(), std::size_t{1});
    QCOMPARE(comp->portalMirrors().size(), std::size_t{1});
    QCOMPARE(comp->scratchpads().size(), std::size_t{1});

    // Separate hide, show, and toggle scratchpad calls with explicit minimized assertions (works even with active tag
    // filter).
    const PluginInvokeResult hideRes = host.invokeAction(QStringLiteral("ws106.hooks"), QStringLiteral("hideDrop"));
    QVERIFY(hideRes.ok);
    QCOMPARE(hideRes.appliedActions, 1);
    QVERIFY(comp->views().hot(v2)->minimized);

    const PluginInvokeResult showRes = host.invokeAction(QStringLiteral("ws106.hooks"), QStringLiteral("showDrop"));
    QVERIFY(showRes.ok);
    QCOMPARE(showRes.appliedActions, 1);
    QVERIFY(!comp->views().hot(v2)->minimized);
    QCOMPARE(comp->activeView(), v2);

    const PluginInvokeResult toggleHideRes =
        host.invokeAction(QStringLiteral("ws106.hooks"), QStringLiteral("toggleDrop"));
    QVERIFY(toggleHideRes.ok);
    QCOMPARE(toggleHideRes.appliedActions, 1);
    QVERIFY(comp->views().hot(v2)->minimized);

    const PluginInvokeResult toggleShowRes =
        host.invokeAction(QStringLiteral("ws106.hooks"), QStringLiteral("toggleDrop"));
    QVERIFY(toggleShowRes.ok);
    QCOMPARE(toggleShowRes.appliedActions, 1);
    QVERIFY(!comp->views().hot(v2)->minimized);

    // Session lock blocks WS106 mutating plugin actions.
    comp->setSessionLocked(true);
    const PluginInvokeResult lockedRes = host.invokeAction(QStringLiteral("ws106.hooks"), QStringLiteral("hideDrop"));
    QVERIFY(lockedRes.ok);
    QCOMPARE(lockedRes.appliedActions, 0);
    QCOMPARE(lockedRes.rejectedActions, 1);
    QVERIFY(!comp->views().hot(v2)->minimized);
    comp->setSessionLocked(false);

    // Trigger external compositor tag, tab group, and scratchpad events (outside plugin dispatch
    // so the re-entrancy guard allows hook delivery).
    QVERIFY(comp->toggleActiveTag("code", out1));
    QVERIFY(comp->cycleTabInGroup(comp->views().hot(v1)->tabGroup, 1));
    QVERIFY(comp->toggleScratchpad("drop"));
    QVERIFY(comp->toggleScratchpad("drop"));

    // Inspect recorded hook counts and enriched compositor snapshot (including scratchpad workspace number).
    const PluginInvokeResult statsRes = host.invokeAction(QStringLiteral("ws106.hooks"), QStringLiteral("stats"));
    QVERIFY(statsRes.ok);
    const QVariantMap stats = statsRes.result.toMap();
    QVERIFY(stats.value(QStringLiteral("outputProfile")).toInt() >= 1);
    QVERIFY(stats.value(QStringLiteral("tagChanged")).toInt() >= 1);
    QVERIFY(stats.value(QStringLiteral("tabGroup")).toInt() >= 1);
    QVERIFY(stats.value(QStringLiteral("scratchpad")).toInt() >= 1);
    QVERIFY(stats.value(QStringLiteral("ruleMatch")).toInt() >= 3);
    QCOMPARE(stats.value(QStringLiteral("ruleMatchedShielded")).toBool(), false);
    QCOMPARE(stats.value(QStringLiteral("lastScratchpad")).toString(), QStringLiteral("drop"));
    QCOMPARE(stats.value(QStringLiteral("wsLayoutMode")).toString(), QStringLiteral("luau"));
    QCOMPARE(stats.value(QStringLiteral("wsLayoutScriptId")).toString(), QStringLiteral("custom/grid.luau"));
    const QVariantList parts = stats.value(QStringLiteral("wsParts")).toList();
    QCOMPARE(parts.size(), 1);
    QCOMPARE(parts.first().toMap().value(QStringLiteral("layoutMode")).toString(), QStringLiteral("off"));
    QCOMPARE(stats.value(QStringLiteral("activeTagsCount")).toInt(), 2);
    QCOMPARE(stats.value(QStringLiteral("tabGroupsCount")).toInt(), 1);
    QCOMPARE(stats.value(QStringLiteral("portalsCount")).toInt(), 1);
    QCOMPARE(stats.value(QStringLiteral("scratchpadsCount")).toInt(), 1);
    QCOMPARE(stats.value(QStringLiteral("firstScratchpadWorkspace")).toInt(), 1);

    // Project-scoped bindScratchpad via Luau replaces v2's prior workspace scratchpad cleanly.
    const PluginInvokeResult projRes = host.invokeAction(QStringLiteral("ws106.hooks"), QStringLiteral("bindProj"),
                                                         QVariantMap{{QStringLiteral("w2"), id2}});
    QVERIFY(projRes.ok);
    QCOMPARE(projRes.appliedActions, 1);
    QCOMPARE(comp->scratchpadNameForView(v2), std::string_view("projpad"));

    // Ungroup + removeWindowTag.
    const PluginInvokeResult ungroupRes =
        host.invokeAction(QStringLiteral("ws106.hooks"), QStringLiteral("ungroup"),
                          QVariantMap{{QStringLiteral("w1"), id1}, {QStringLiteral("w2"), id2}});
    QVERIFY(ungroupRes.ok);
    QCOMPARE(ungroupRes.appliedActions, 2);
    QCOMPARE(comp->tabGroups().size(), std::size_t{0});
    QVERIFY(comp->viewTags(v1).empty());

    // Malformed actions (including scriptId path traversal) are cleanly rejected.
    const PluginInvokeResult badRes = host.invokeAction(QStringLiteral("ws106.hooks"), QStringLiteral("badActions"),
                                                        QVariantMap{{QStringLiteral("w1"), id1}});
    QVERIFY(badRes.ok);
    QCOMPARE(badRes.appliedActions, 0);
    QCOMPARE(badRes.rejectedActions, 6);

    // Placement refuses the mode, and then takes the same mode.
    bool saves = false;
    PlacementObserver observer;
    observer.userData = &saves;
    observer.onWorkspaceLayoutModeChanged = [](void* data, WorkspaceId, WorkspaceLayoutMode, std::string_view, bool) {
        return *static_cast<bool*>(data);
    };
    comp->setPlacementObserver(observer);
    const auto clearObserver = qScopeGuard([&] {
        comp->setPlacementObserver(PlacementObserver{});
    });
    const auto scrollMode = [&] {
        return host.invokeAction(QStringLiteral("ws106.hooks"), QStringLiteral("scrollMode"), {});
    };
    QCOMPARE(comp->workspaceLayoutMode(comp->activeWorkspace()), WorkspaceLayoutMode::Luau);
    QCOMPARE(scrollMode().rejectedActions, 1);
    QCOMPARE(comp->workspaceLayoutMode(comp->activeWorkspace()), WorkspaceLayoutMode::Luau);
    QCOMPARE(comp->workspaceLayoutScriptId(comp->activeWorkspace()), std::string_view("custom/grid.luau"));
    saves = true;
    QCOMPARE(scrollMode().appliedActions, 1);
    QCOMPARE(comp->workspaceLayoutMode(comp->activeWorkspace()), WorkspaceLayoutMode::Scroll);
}

QTEST_GUILESS_MAIN(Phase13dScriptingTest)
#include "test_phase13d_scripting.moc"
