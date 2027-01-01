// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <config/PhosphorConfig.h>
#include <core/Compositor.h>
#include <core/DecorationStyle.h>
#include <core/Effects.h>
#include <core/FramePlan.h>
#include <gpu/DecorationThemePack.h>
#include <gpu/GpuDevice.h>
#include <gpu/HeadlessSwapchain.h>
#include <gpu/Renderer.h>
#include <gpu/SsdChromeCache.h>
#include <ipc/EffectsIpcTarget.h>
#include <ipc/WindowsIpcTarget.h>
#include <qpa/PhosphorPlatformIntegration.h>

#include <PhosphorIpc/IpcRouter.h>

#include <QColor>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QPolygonF>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QtPlugin>

#include <wayland-client.h>

#ifdef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
#include "ext-background-effect-v1-client-protocol.h"
#endif
#include "ext-session-lock-v1-client-protocol.h"
#ifndef Q_MOC_RUN
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wkeyword-macro"
#endif
#define namespace layer_namespace
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#undef namespace
#if defined(__clang__)
#pragma clang diagnostic pop
#endif
#endif
#include "xdg-decoration-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"

#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

Q_IMPORT_PLUGIN(PhosphorIntegrationPlugin)

using namespace Phosphor;

namespace {

OutputSpec makeOutputSpec(std::int32_t w, std::int32_t h)
{
    OutputSpec spec;
    spec.name = "HEADLESS-1";
    spec.width = w;
    spec.height = h;
    spec.refreshMilliHz = 60000;
    spec.scale = 1.0;
    spec.x = 0;
    spec.y = 0;
    return spec;
}

constexpr const char* kPhase12ConfigJson = R"json({
  "effects": {
    "blurEnabled": true,
    "blurRadiusPx": 18,
    "blurStrength": 0.85,
    "blurNoise": 0.04,
    "blurBrightness": 1.10,
    "blurContrast": 1.15,
    "blurSaturation": 1.25,
    "analyticShadows": true,
    "wobblyEnabled": true,
    "wobblyStiffness": 0.22,
    "wobblyDrag": 0.82,
    "layoutTransitionMs": 260,
    "workspaceSwitchMs": 300,
    "windowAnimMs": 140
  }
})json";

struct ScopedEnvVar
{
    QByteArray name;
    bool hadPrev = false;
    QByteArray prevVal;

    ScopedEnvVar(const char* key, const QByteArray& val, bool unset = false)
        : name(key)
        , hadPrev(qEnvironmentVariableIsSet(key))
        , prevVal(hadPrev ? qgetenv(key) : QByteArray{})
    {
        if (unset) {
            qunsetenv(key);
        } else {
            qputenv(key, val);
        }
    }

    ~ScopedEnvVar()
    {
        if (hadPrev) {
            qputenv(name.constData(), prevVal);
        } else {
            qunsetenv(name.constData());
        }
    }
};

struct ScopedTestEnv
{
    QTemporaryDir dir;
    std::vector<std::unique_ptr<ScopedEnvVar>> vars;

    ScopedTestEnv()
    {
        if (!dir.isValid()) {
            return;
        }
        const QString root = dir.path();
        const QString runtime = root + QStringLiteral("/runtime");
        const QString home = root + QStringLiteral("/home");
        const QString config = root + QStringLiteral("/config");
        const QString data = root + QStringLiteral("/data");
        QDir().mkpath(runtime);
        QDir().mkpath(home);
        QDir().mkpath(config);
        QDir().mkpath(data);
        ::chmod(runtime.toUtf8().constData(), 0700);
        if (QDir(QStringLiteral("/usr/share/vulkan")).exists()) {
            (void)QFile::link(QStringLiteral("/usr/share/vulkan"), data + QStringLiteral("/vulkan"));
        }

        vars.push_back(std::make_unique<ScopedEnvVar>("XDG_RUNTIME_DIR", runtime.toUtf8()));
        vars.push_back(std::make_unique<ScopedEnvVar>("HOME", home.toUtf8()));
        vars.push_back(std::make_unique<ScopedEnvVar>("XDG_CONFIG_HOME", config.toUtf8()));
        vars.push_back(std::make_unique<ScopedEnvVar>("XDG_CONFIG_DIRS", config.toUtf8()));
        vars.push_back(std::make_unique<ScopedEnvVar>("XDG_DATA_HOME", data.toUtf8()));
        vars.push_back(std::make_unique<ScopedEnvVar>("XDG_DATA_DIRS", data.toUtf8()));
        vars.push_back(std::make_unique<ScopedEnvVar>("DBUS_SESSION_BUS_ADDRESS", QByteArray{}, /*unset=*/true));
        vars.push_back(std::make_unique<ScopedEnvVar>("XDG_SESSION_ID", QByteArray{}, /*unset=*/true));
    }

    [[nodiscard]] QString runtimePath(const QString& rel) const
    {
        return dir.path() + QStringLiteral("/runtime/") + rel;
    }
};

int createShmFd(std::size_t size)
{
    int fd = ::memfd_create("phosphor-p12-shm", MFD_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    if (::ftruncate(fd, static_cast<off_t>(size)) < 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

void pumpWayland(wl_display* clientDisplay, Compositor& comp, int rounds = 6)
{
    for (int i = 0; i < rounds; ++i) {
        if (clientDisplay) {
            wl_display_flush(clientDisplay);
        }
        comp.display().dispatchPending(0);
        comp.display().flushClients();
        if (clientDisplay) {
            wl_display_dispatch_pending(clientDisplay);
            if (wl_display_prepare_read(clientDisplay) == 0) {
                pollfd pfd{};
                pfd.fd = wl_display_get_fd(clientDisplay);
                pfd.events = POLLIN;
                if (::poll(&pfd, 1, 5) > 0) {
                    wl_display_read_events(clientDisplay);
                } else {
                    wl_display_cancel_read(clientDisplay);
                }
            }
            wl_display_dispatch_pending(clientDisplay);
        }
        comp.display().dispatchPending(0);
        comp.display().flushClients();
    }
}

struct ShmClientBuffer
{
    wl_shm_pool* pool = nullptr;
    wl_buffer* buffer = nullptr;
    std::uint32_t* pixels = nullptr;
    std::size_t byteSize = 0;
    std::int32_t width = 0;
    std::int32_t height = 0;

    bool create(wl_shm* shm, std::int32_t w, std::int32_t h, std::uint32_t argbPixel,
                std::uint32_t format = WL_SHM_FORMAT_ARGB8888)
    {
        destroy();
        width = w;
        height = h;
        byteSize = static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u;
        const int fd = createShmFd(byteSize);
        if (fd < 0) {
            return false;
        }
        void* mem = ::mmap(nullptr, byteSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (mem == MAP_FAILED) {
            ::close(fd);
            return false;
        }
        pixels = static_cast<std::uint32_t*>(mem);
        for (std::size_t i = 0; i < static_cast<std::size_t>(w) * static_cast<std::size_t>(h); ++i) {
            pixels[i] = argbPixel;
        }
        pool = wl_shm_create_pool(shm, fd, static_cast<std::int32_t>(byteSize));
        ::close(fd);
        if (!pool) {
            destroy();
            return false;
        }
        buffer = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, format);
        return buffer != nullptr;
    }

    void destroy()
    {
        if (buffer) {
            wl_buffer_destroy(buffer);
            buffer = nullptr;
        }
        if (pool) {
            wl_shm_pool_destroy(pool);
            pool = nullptr;
        }
        if (pixels) {
            ::munmap(pixels, byteSize);
            pixels = nullptr;
        }
        byteSize = 0;
        width = 0;
        height = 0;
    }

    ~ShmClientBuffer()
    {
        destroy();
    }
};

struct TestClient
{
    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_compositor* compositor = nullptr;
    wl_shm* shm = nullptr;
    wl_subcompositor* subcompositor = nullptr;
    xdg_wm_base* xdgWmBase = nullptr;
    zxdg_decoration_manager_v1* decorationMgr = nullptr;
    ext_session_lock_manager_v1* sessionLockMgr = nullptr;
    zwlr_layer_shell_v1* layerShell = nullptr;
#ifdef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
    ext_background_effect_manager_v1* bgEffectMgr = nullptr;
    std::vector<std::uint32_t> bgCapabilitiesLog;

    static void handleBgCapabilities(void* data, ext_background_effect_manager_v1*, std::uint32_t caps)
    {
        auto* self = static_cast<TestClient*>(data);
        self->bgCapabilitiesLog.push_back(caps);
    }
#endif

    static void handleGlobal(void* data, wl_registry* reg, std::uint32_t name, const char* iface, std::uint32_t version)
    {
        auto* self = static_cast<TestClient*>(data);
        if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
            self->compositor = static_cast<wl_compositor*>(
                wl_registry_bind(reg, name, &wl_compositor_interface, std::min<std::uint32_t>(version, 4)));
        } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
            self->shm = static_cast<wl_shm*>(wl_registry_bind(reg, name, &wl_shm_interface, 1));
        } else if (std::strcmp(iface, wl_subcompositor_interface.name) == 0) {
            self->subcompositor =
                static_cast<wl_subcompositor*>(wl_registry_bind(reg, name, &wl_subcompositor_interface, 1));
        } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0) {
            self->xdgWmBase = static_cast<xdg_wm_base*>(
                wl_registry_bind(reg, name, &xdg_wm_base_interface, std::min<std::uint32_t>(version, 2)));
        } else if (std::strcmp(iface, zxdg_decoration_manager_v1_interface.name) == 0) {
            self->decorationMgr = static_cast<zxdg_decoration_manager_v1*>(
                wl_registry_bind(reg, name, &zxdg_decoration_manager_v1_interface, 1));
        } else if (std::strcmp(iface, ext_session_lock_manager_v1_interface.name) == 0) {
            self->sessionLockMgr = static_cast<ext_session_lock_manager_v1*>(
                wl_registry_bind(reg, name, &ext_session_lock_manager_v1_interface, 1));
        } else if (std::strcmp(iface, zwlr_layer_shell_v1_interface.name) == 0) {
            self->layerShell = static_cast<zwlr_layer_shell_v1*>(
                wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface, std::min<std::uint32_t>(version, 4)));
        }
#ifdef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
        else if (std::strcmp(iface, ext_background_effect_manager_v1_interface.name) == 0) {
            self->bgEffectMgr = static_cast<ext_background_effect_manager_v1*>(
                wl_registry_bind(reg, name, &ext_background_effect_manager_v1_interface, 1));
            static const ext_background_effect_manager_v1_listener kBgListener{&handleBgCapabilities};
            ext_background_effect_manager_v1_add_listener(self->bgEffectMgr, &kBgListener, self);
        }
#endif
    }

    static void handleGlobalRemove(void*, wl_registry*, std::uint32_t)
    {
    }

    bool connect(const std::string& socketName, Compositor& comp)
    {
        display = wl_display_connect(socketName.c_str());
        if (!display) {
            return false;
        }
        registry = wl_display_get_registry(display);
        static const wl_registry_listener kRegListener{&handleGlobal, &handleGlobalRemove};
        wl_registry_add_listener(registry, &kRegListener, this);
        pumpWayland(display, comp, 8);
        return compositor && shm && xdgWmBase;
    }

    void disconnect()
    {
#ifdef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
        if (bgEffectMgr) {
            ext_background_effect_manager_v1_destroy(bgEffectMgr);
            bgEffectMgr = nullptr;
        }
#endif
        if (layerShell) {
            zwlr_layer_shell_v1_destroy(layerShell);
            layerShell = nullptr;
        }
        if (subcompositor) {
            wl_subcompositor_destroy(subcompositor);
            subcompositor = nullptr;
        }
        if (sessionLockMgr) {
            ext_session_lock_manager_v1_destroy(sessionLockMgr);
            sessionLockMgr = nullptr;
        }
        if (decorationMgr) {
            zxdg_decoration_manager_v1_destroy(decorationMgr);
            decorationMgr = nullptr;
        }
        if (xdgWmBase) {
            xdg_wm_base_destroy(xdgWmBase);
            xdgWmBase = nullptr;
        }
        if (shm) {
            wl_shm_destroy(shm);
            shm = nullptr;
        }
        if (compositor) {
            wl_compositor_destroy(compositor);
            compositor = nullptr;
        }
        if (registry) {
            wl_registry_destroy(registry);
            registry = nullptr;
        }
        if (display) {
            wl_display_disconnect(display);
            display = nullptr;
        }
    }

    ~TestClient()
    {
        disconnect();
    }
};

struct TestToplevel
{
    wl_surface* surface = nullptr;
    xdg_surface* xdgSurf = nullptr;
    xdg_toplevel* toplevel = nullptr;
    zxdg_toplevel_decoration_v1* decoration = nullptr;
    ShmClientBuffer buf;
    /// The window geometry that map() sets, when it is not empty (a window with client-side shadows).
    RectI windowGeometry;
    bool configured = false;
    std::uint32_t configureSerial = 0;

    static void handleXdgConfigure(void* data, xdg_surface* xs, std::uint32_t serial)
    {
        auto* self = static_cast<TestToplevel*>(data);
        self->configured = true;
        self->configureSerial = serial;
        xdg_surface_ack_configure(xs, serial);
    }
    static void handleToplevelConfigure(void*, xdg_toplevel*, std::int32_t, std::int32_t, wl_array*)
    {
    }
    static void handleToplevelClose(void*, xdg_toplevel*)
    {
    }

    bool map(TestClient& client, Compositor& comp, std::int32_t w, std::int32_t h, std::uint32_t argbPixel,
             bool requestSsd = false, std::uint32_t shmFormat = WL_SHM_FORMAT_ARGB8888)
    {
        surface = wl_compositor_create_surface(client.compositor);
        xdgSurf = xdg_wm_base_get_xdg_surface(client.xdgWmBase, surface);
        static const xdg_surface_listener kXsListener{&handleXdgConfigure};
        xdg_surface_add_listener(xdgSurf, &kXsListener, this);
        toplevel = xdg_surface_get_toplevel(xdgSurf);
        static const xdg_toplevel_listener kTlListener{&handleToplevelConfigure, &handleToplevelClose, nullptr,
                                                       nullptr};
        xdg_toplevel_add_listener(toplevel, &kTlListener, this);
        if (requestSsd && client.decorationMgr) {
            decoration = zxdg_decoration_manager_v1_get_toplevel_decoration(client.decorationMgr, toplevel);
            zxdg_toplevel_decoration_v1_set_mode(decoration, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
        }
        wl_surface_commit(surface);
        pumpWayland(client.display, comp, 8);
        if (!configured) {
            return false;
        }
        if (!buf.create(client.shm, w, h, argbPixel, shmFormat)) {
            return false;
        }
        if (!windowGeometry.isEmpty()) {
            xdg_surface_set_window_geometry(xdgSurf, windowGeometry.x, windowGeometry.y, windowGeometry.width,
                                            windowGeometry.height);
        }
        wl_surface_attach(surface, buf.buffer, 0, 0);
        wl_surface_damage_buffer(surface, 0, 0, w, h);
        wl_surface_commit(surface);
        pumpWayland(client.display, comp, 8);
        return true;
    }

    void destroy()
    {
        if (decoration) {
            zxdg_toplevel_decoration_v1_destroy(decoration);
            decoration = nullptr;
        }
        if (toplevel) {
            xdg_toplevel_destroy(toplevel);
            toplevel = nullptr;
        }
        if (xdgSurf) {
            xdg_surface_destroy(xdgSurf);
            xdgSurf = nullptr;
        }
        if (surface) {
            wl_surface_destroy(surface);
            surface = nullptr;
        }
        buf.destroy();
    }

    ~TestToplevel()
    {
        destroy();
    }
};

} // namespace

class Phase12EffectsTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void analyticShadowGaussianAndCutout();
    void staticBlurCacheAndInvalidation();
    void liveBlurTwoStepDamageAndAlphaMask();
    void wobblySpringPhysicsAndMeshRender();
    void layoutCrossfadeAndDragCancel();
    void retargetedMorphKeepsTheShownContent_data();
    void retargetedMorphKeepsTheShownContent();
    void morphOfAClientThatStaysLateKeepsItsContent();
    void morphMovesTheLiveWindow();
    void morphPositionOvershoots();
    void morphKeepsTheSizeOfShadowsAndButtons();
    void stretchedDrawKeepsItsMargins();
    void morphMovesSubsurfacesAndPopups();
    void morphFollowsACommitOfAnotherSize();
    void morphKeepsTheShadowsOfALateClient();
    void aLateClientGoesToItsOwnSizeWithoutAJump();
    void morphBendsToATargetThatChanges();
    void aMorphNextToAResizedWindowEnds();
    void aCropInAMorphStaysAtTheShownFrame();
    void aCropInAMorphKeepsTheInputAndTheOutputs_data();
    void aCropInAMorphKeepsTheInputAndTheOutputs();
    void aMorphAfterACroppedOneShowsTheSameContent_data();
    void aMorphAfterACroppedOneShowsTheSameContent();
    void aSnapshotKeepsTheCropAfterTheClientAnswers();
    void aSnapshotStaysWhenTheTargetChanges();
    void aMorphDamagesOnlyWhereItIsShown();
    void aPackShowsALargerOldPictureOnTheNextOutput();
    void aCroppedSnapshotStaysInTheFrameAndTheWorkspace_data();
    void aCroppedSnapshotStaysInTheFrameAndTheWorkspace();
    void aCropFollowsAnX11ClientThatResizes();
    void theSharesGoOnWithoutAJump();
    void aPackEndsAtTheEdgeOfTheOutput();
    void aSecondSizeKeepsTheLiveContent_data();
    void aSecondSizeKeepsTheLiveContent();
    void aSlowClientDoesNotTurnTheMorphBack();
    void aRemovedOutputLeavesTheMorph();
    void morphStepsDamageWhereTheWindowIsShown();
    void morphLeavesTheOutputWithoutTheCropOfTheNewOne();
    void theTabIndicatorMovesWithTheMorph();
    void transformAppliesAfterTheMorph();
    void morphDrawsTheSnapshotAsItWasCaptured();
    void morphBlursBehindTheShownWindow();
    void morphDoesNotChangeTheOutputsOfTheSurface();
    void morphDrawsOnEachOutputThatItReaches();
    void packDrawsOnlyWhereItsRectsReach();
    void aMorphOverAPlaneCandidateBlocksThePlane();
    void aCancelledMorphLeavesTheSceneAsItWas();
    void aMorphShowsNothingBehindTheWindow_data();
    void aMorphShowsNothingBehindTheWindow();
    void aMorphMixesTheOldAndTheNewPicture_data();
    void aMorphMixesTheOldAndTheNewPicture();
    void aMorphShowsAPopupOnceAndSolid_data();
    void aMorphShowsAPopupOnceAndSolid();
    void aMovedWindowKeepsEachPixel();
    void aMorphMixesLightOnAnHdrOutput();
    void aMorphKeepsTheRoundCorners_data();
    void aMorphKeepsTheRoundCorners();
    void aMorphOnTwoOutputsIsSolid();
    void aTiltedMorphStaysBehindANearerWindow();
    void aTiltedMorphHidesAFartherWindowAboveIt_data();
    void aTiltedMorphHidesAFartherWindowAboveIt();
    void aTiltedWindowWithOtherColorsIsTilted_data();
    void aTiltedWindowWithOtherColorsIsTilted();
    void aTiltedWindowWithLightAboveItsAlphaIsNotBrighter();
    void aMorphKeepsTheHighlightsOnAnHdrOutput_data();
    void aMorphKeepsTheHighlightsOnAnHdrOutput();
    void twoWobblingWindowsFollowTheOutputOfEachOther_data();
    void twoWobblingWindowsFollowTheOutputOfEachOther();
    void aTiltedWindowHidesOnlyWhatItsKindHides_data();
    void aTiltedWindowHidesOnlyWhatItsKindHides();
    void aTiltedLateWindowHidesAFartherOne_data();
    void aTiltedLateWindowHidesAFartherOne();
    void aCroppedWindowShowsWhatIsBehindItsSeeThroughPart();
    void aSeeThroughPartOfATiltedSolidWindowHidesNothing();
    void aTiltedShadedWindowHidesAFartherOne();
    void aTiltedChildWithOtherColorsIsTiltedInAGlide();
    void aMorphHasTheColorsOfEachHdrOutput_data();
    void aMorphHasTheColorsOfEachHdrOutput();
    void aMorphFollowsTheBrightnessOfTheOutput();
    void aClosedWindowKeepsTheHighlightsOnAnHdrOutput();
    void theSidesOfTheCubeAreAsDarkOnAnHdrOutput();
    void aCaptureOfAnHdrOutputHasTheColorsOfAnSdrOne_data();
    void aCaptureOfAnHdrOutputHasTheColorsOfAnSdrOne();
    void aCaptureOfAnHdrOutputShowsTheHighlights();
    void whiteIsAsBrightInEachViewOfTheDesktop_data();
    void whiteIsAsBrightInEachViewOfTheDesktop();
    void anHdrWindowKeepsItsColorInEachViewOfTheDesktop_data();
    void anHdrWindowKeepsItsColorInEachViewOfTheDesktop();
    void aTiltedMorphThatIsTooLargeForALayerIsSolid();
    void aTiltedMorphShowsThePartFromOutsideTheOutput();
    void aPartOfAWobblyMeshIsTheSameSurface();
    void aWobbleGoesWithTheWindow();
    void aCroppedWindowWobblesInItsFrame();
    void aWobbleKeepsItsLayerAtAFractionalScale();
    void theOutputsOfASurfaceDoNotFollowTheWobble();
    void aWindowThatAShaderDrawsIsNotOnItsMesh();
    void eachOutputShowsAWobblingWindowInOneWay_data();
    void eachOutputShowsAWobblingWindowInOneWay();
    void aWobblingWindowHasTheShapeOfItsMesh_data();
    void aWobblingWindowHasTheShapeOfItsMesh();
    void aSubsurfaceOutsideOfAWobblingWindowIsRepainted_data();
    void aSubsurfaceOutsideOfAWobblingWindowIsRepainted();
    void theWholeWindowIsOnTheWobblyMesh_data();
    void theWholeWindowIsOnTheWobblyMesh();
    void morphsThatOverlapShowEachOther();
    void theTwoPicturesOfAMorphFollowEachOther();
    void aMorphOfAWobblingWindowIsSolid_data();
    void aMorphOfAWobblingWindowIsSolid();
    void theOverviewShowsAMorphingWindowSolid();
    void windowGeometryEffectsCoverTheShadows();
    void shadingDoubleClickAndSsdCascade();
    void tabGroupsVisibilityAndDissolve();
    void workspaceStreamsOverviewAndSlide();
    void effectsConfigAndIpcTarget();
    void extBackgroundEffectProtocolAndXrgbBlur();
    void multiRectAndLiveLayerBackdropBlur();
    void stackedLiveBlursTakeTheDamageOfTheOnesBelow();
    void aPartialRepaintOfStackedBlursMatchesAFullOne();
    void aCropCutsTheWindowInsideTheOutput_data();
    void aCropCutsTheWindowInsideTheOutput();
    void theStaticBlurCacheServesASmallerRadius();
    void sessionLockCancelsOverviewAndHidesWorkspaces();
    void tabGroupReassignMultiOutputFractionalAndClamp();
    void closeGhostLifecycleAndDecoratedCapture();
    void minimizeUnminimizeAndIconRect();
    void ghostCleanupOnOutputRemoveDisableAndDeviceLoss();
    void tier2dWindowBehaviorAndSvgDecorationTheme();
    void svgThemePackFrameBordersOrnamentsLayoutAndPackages();
};

namespace {

/// Gives outputs an overlay plane and draws nothing.
class PlaneBackend final : public IBackend
{
public:
    explicit PlaneBackend(std::vector<OutputSpec> specs)
        : m_specs(std::move(specs))
    {
    }
    [[nodiscard]] std::string_view name() const noexcept override
    {
        return "plane-test";
    }
    [[nodiscard]] bool start(Compositor& compositor) override
    {
        for (const OutputSpec& spec : m_specs) {
            m_outputs.push_back(compositor.addOutput(spec));
        }
        return true;
    }
    void stop(Compositor& compositor) override
    {
        for (const OutputId id : m_outputs) {
            compositor.removeOutput(id);
        }
    }
    [[nodiscard]] bool supportsOverlayPlanes(OutputId) const noexcept override
    {
        return true;
    }

private:
    std::vector<OutputSpec> m_specs;
    std::vector<OutputId> m_outputs;
};

/// A compositor with one client and no GPU. The snapshots of the morphs are only an ID, so a test checks the plans.
struct MorphScene
{
    static constexpr std::uint64_t kStartNs = 5'000'000'000ULL;

    ScopedTestEnv env;
    Compositor comp;
    TestClient client;
    RectI clipAtCapture; ///< The clip of the content at the last capture
    SnapshotCaptureResult capture; ///< What the next capture gives, when its texture is not 0

    ~MorphScene()
    {
        client.disconnect();
        comp.shutdown();
    }

    bool init(const char* socket, std::vector<OutputSpec> specs)
    {
        if (!comp.init(std::make_unique<PlaneBackend>(std::move(specs)), socket)) {
            return false;
        }
        SnapshotHooks hooks;
        hooks.userData = this;
        hooks.onCaptureViewComposite = [](void* data, ViewId view, SnapshotCaptureFlags, SnapshotCaptureResult* out) {
            auto* const self = static_cast<MorphScene*>(data);
            *out = self->capture;
            const ViewHot* const vh = self->comp.views().hot(view);
            self->clipAtCapture =
                self->comp.scene().hot(self->comp.surfaces().hot(vh->surface)->containerNode)->childClipLocalGeometry;
            if (out->textureId == 0) {
                out->textureId = 77;
                out->frameRect = self->comp.views().hot(view)->geometry;
                out->canvasRect = self->comp.viewSurfaceRect(view, out->frameRect);
            }
            return true;
        };
        comp.setSnapshotHooks(hooks);
        EffectsConfig fx = comp.effectsConfig();
        fx.animationsEnabled = false;
        comp.setEffectsConfig(fx);
        comp.setClockOverrideNs(kStartNs);
        return client.connect(comp.display().socketName(), comp);
    }

    /// Starts a morph from @p from to @p to, and shows it after @p ms of 200.
    const LayoutCrossfadeState* morph(ViewId view, const RectI& from, const RectI& to, std::uint64_t ms = 60)
    {
        (void)comp.setViewGeometry(view, from, /*interactive=*/false);
        EffectsConfig fx = comp.effectsConfig();
        fx.animationsEnabled = true;
        fx.layoutTransitionMs = 200;
        comp.setEffectsConfig(fx);
        (void)comp.setViewGeometry(view, to, /*interactive=*/false);
        (void)comp.advanceEffects(kStartNs + ms * 1'000'000ULL);
        return comp.activeLayoutCrossfadeForView(view);
    }

    /// The plan of a frame that repaints @p damage, or the whole output when it is empty.
    [[nodiscard]] OutputFramePlan plan(OutputId output, const RectI& damage = {})
    {
        OutputDamageRing::DamageList full;
        full.add(damage.isEmpty() ? comp.outputs().hot(output)->logicalGeometry : damage);
        OutputFramePlan result(comp.frameArena().resource());
        buildOutputFramePlan(comp, output, full, SoftwareCursorState{}, DebugRenderMode::None, comp.backgroundColor(),
                             comp.frameArena(), result);
        return result;
    }

    [[nodiscard]] SurfaceId surfaceOf(wl_surface* surface) const
    {
        const std::uint32_t protocolId = wl_proxy_get_id(reinterpret_cast<wl_proxy*>(surface));
        for (const SurfaceId id : comp.surfaces().ids()) {
            const SurfaceCold* const sc = comp.surfaces().cold(id);
            if (sc && sc->resource && wl_resource_get_id(sc->resource) == protocolId) {
                return id;
            }
        }
        return {};
    }
};

/// The rect that all draws of @p surface cover.
RectI drawnRect(const OutputFramePlan& plan, SurfaceId surface)
{
    RectI bounds;
    for (const QuadDrawItem& item : plan.draws) {
        if (item.surface == surface && item.op == DrawOpKind::TexturedSurface) {
            bounds = bounds.united(item.dstPixels);
        }
    }
    return bounds;
}

/// @p rect in the content of @p from, stretched with it to @p to.
RectI stretchedIn(const RectI& rect, const RectI& from, const RectI& to)
{
    const auto edge = [](std::int64_t v, std::int32_t begin, std::int32_t size, std::int32_t toBegin,
                         std::int32_t toSize) {
        return toBegin + std::llround(static_cast<double>(v - begin) * toSize / size);
    };
    return RectI::fromEdges(edge(rect.x, from.x, from.width, to.x, to.width),
                            edge(rect.y, from.y, from.height, to.y, to.height),
                            edge(rect.right64(), from.x, from.width, to.x, to.width),
                            edge(rect.bottom64(), from.y, from.height, to.y, to.height));
}

/// A surface with one color for a subsurface or a popup.
struct ColorSurface
{
    wl_surface* surface = nullptr;
    ShmClientBuffer buffer;

    bool create(TestClient& client)
    {
        surface = wl_compositor_create_surface(client.compositor);
        return surface != nullptr;
    }
    bool show(TestClient& client, std::int32_t w, std::int32_t h, std::uint32_t argb,
              std::uint32_t format = WL_SHM_FORMAT_ARGB8888)
    {
        if (!buffer.create(client.shm, w, h, argb, format)) {
            return false;
        }
        wl_surface_attach(surface, buffer.buffer, 0, 0);
        wl_surface_damage_buffer(surface, 0, 0, w, h);
        wl_surface_commit(surface);
        return true;
    }
};

/// Draws morphs with the renderer. The window colors are premultiplied, and the background is blue.
struct MorphPixels
{
    static constexpr std::uint64_t kStartNs = 5'000'000'000ULL;

    ScopedTestEnv env;
    Compositor comp;
    GpuDevice gpu;
    Renderer renderer;
    TestClient client;
    OutputId out;
    std::uint32_t frameMs = 0;
    bool attached = false;
    bool repaintsAll = false; ///< Each frame repaints all, and the buffers get no other care.

    ~MorphPixels()
    {
        client.disconnect();
        if (attached) {
            renderer.detachCompositor(comp);
            renderer.shutdown();
        }
        comp.shutdown();
        gpu.shutdown();
    }

    bool init(double scale = 1.0, bool twoOutputs = false)
    {
        OutputSpec spec = makeOutputSpec(640, 480);
        spec.scale = scale;
        spec.hdrCapable = true;
        std::vector<OutputSpec> specs{spec};
        if (twoOutputs) {
            OutputSpec second = spec;
            second.name = "HEADLESS-2";
            second.x = 640;
            second.hasExplicitPosition = true;
            specs.push_back(second);
        }
        if (!comp.init(std::make_unique<HeadlessBackend>(std::move(specs))) || !renderer.init(&gpu)) {
            return false;
        }
        renderer.attachCompositor(comp);
        attached = true;
        out = comp.outputs().ids().front();
        for (const OutputId id : comp.outputs().ids()) {
            renderer.onOutputAdded(id, 640, 480);
        }
        comp.setBackgroundColor({0.0f, 0.0f, 1.0f, 1.0f});
        EffectsConfig fx = comp.effectsConfig();
        fx.animationsEnabled = false;
        comp.setEffectsConfig(fx);
        comp.setClockOverrideNs(kStartNs);
        return client.connect(comp.display().socketName(), comp);
    }

    void animate()
    {
        EffectsConfig fx = comp.effectsConfig();
        fx.animationsEnabled = true;
        fx.layoutTransitionMs = 200;
        comp.setEffectsConfig(fx);
    }

    /// Renders a frame @p ms after the start. It repaints only what changed, unless @p all is set.
    bool frame(std::uint64_t ms, bool all = false)
    {
        comp.setClockOverrideNs(kStartNs + ms * 1'000'000ULL);
        const auto render = [&] {
            return QTest::qWaitFor([&] {
                return renderer.renderFrame(comp, ++frameMs, all || repaintsAll) > 0;
            });
        };
        if (!all || repaintsAll) {
            return render();
        }
        // A full repaint damages all of each other buffer. Repaint them too, or the next frames are also full.
        if (!render()) {
            return false;
        }
        all = false;
        for (std::size_t buffer = 0; buffer < HeadlessSwapchain::BufferCount; ++buffer) {
            for (const OutputId id : comp.outputs().ids()) {
                const RectI& output = comp.outputs().hot(id)->logicalGeometry;
                comp.damageGlobalRect(RectI{output.x, output.y, 1, 1});
            }
            if (!render()) {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] QImage picture(OutputId of = {})
    {
        QImage image;
        return renderer.captureOutput(comp, of.isValid() ? of : out, image) ? image : QImage{};
    }

    /// What a program gets that captures the screen. It is sRGB, also for an HDR output.
    [[nodiscard]] QImage screenCapture()
    {
        const OutputHot& output = *comp.outputs().hot(out);
        QImage image(output.pixelWidth, output.pixelHeight, QImage::Format_RGBA8888);
        const ImageCaptureHooks& hooks = comp.imageCaptureHooks();
        const bool ok = hooks.captureOutputRgba(hooks.userData, out, /*paintCursors=*/false, image.bits(),
                                                image.width(), image.height(), static_cast<int>(image.bytesPerLine()));
        return ok ? image : QImage{};
    }

    /// True if a repaint of the whole outputs gives the pictures that the partial one gave.
    bool fullRepaintIsTheSame(std::uint64_t ms)
    {
        std::vector<QImage> partial;
        for (const OutputId id : comp.outputs().ids()) {
            partial.push_back(picture(id));
        }
        if (!frame(ms, true)) {
            return false;
        }
        std::size_t next = 0;
        return std::ranges::all_of(comp.outputs().ids(), [&](OutputId id) {
            return picture(id) == partial[next++];
        });
    }

    [[nodiscard]] QPoint pixelAt(double x, double y) const
    {
        const double scale = comp.outputs().hot(out)->fractionalScale;
        return {static_cast<int>(x * scale), static_cast<int>(y * scale)};
    }

    void recolor(TestToplevel& win, std::uint32_t argb)
    {
        std::fill_n(win.buf.pixels, static_cast<std::size_t>(win.buf.width) * win.buf.height, argb);
        wl_surface_attach(win.surface, win.buf.buffer, 0, 0);
        wl_surface_damage_buffer(win.surface, 0, 0, win.buf.width, win.buf.height);
        wl_surface_commit(win.surface);
        pumpWayland(client.display, comp, 6);
    }
};

/// Shows @p view of the desktop 60 ms after its start. @p other is a second workspace.
bool showDesktopView(MorphPixels& scene, const QString& view, WorkspaceId other)
{
    Compositor& comp = scene.comp;
    if (view == QLatin1String("switch") || view == QLatin1String("peek")) {
        EffectsConfig fx = comp.effectsConfig();
        fx.animationsEnabled = true;
        fx.workspaceSwitchMs = 200;
        comp.setEffectsConfig(fx);
    }
    if (view == QLatin1String("switch")) {
        comp.activateWorkspace(other);
        if (comp.workspaceStream().mode != WorkspaceStreamMode::SwitchSlide) {
            return false;
        }
    } else if (view == QLatin1String("overview")) {
        comp.setWorkspaceOverview(true);
    } else if (view == QLatin1String("wall")) {
        comp.setWorkspaceOverview3D(true);
    } else if (view == QLatin1String("cube")) {
        comp.setWorkspaceCube(true);
    } else if (view == QLatin1String("peek")) {
        comp.setDesktopPeek(true);
    } else {
        StripScrollState strip;
        strip.active = true;
        comp.setOutputStripScrollState(scene.out, strip);
    }
    // The peek fades the windows from its start on, so only its first frame shows them alone.
    return scene.frame(view == QLatin1String("peek") ? 0 : 60, true)
        && (comp.isWorkspaceStreamActiveForOutput(scene.out) || comp.isDesktopPeekActive()
            || comp.activeStripScrollForOutput(scene.out) != nullptr);
}

using Premultiplied = std::array<double, 4>; ///< Red, green, blue, alpha from 0 to 255

Premultiplied premultiplied(std::uint32_t argb)
{
    return {double((argb >> 16) & 0xFF), double((argb >> 8) & 0xFF), double(argb & 0xFF), double(argb >> 24)};
}

Premultiplied over(const Premultiplied& top, const Premultiplied& below)
{
    Premultiplied result{};
    for (std::size_t c = 0; c < 4; ++c) {
        result[c] = top[c] + below[c] * (1.0 - top[3] / 255.0);
    }
    return result;
}

Premultiplied mixed(const Premultiplied& from, const Premultiplied& to, double t)
{
    Premultiplied result{};
    for (std::size_t c = 0; c < 4; ++c) {
        result[c] = from[c] * (1.0 - t) + to[c] * t;
    }
    return result;
}

double difference(QRgb shown, const Premultiplied& expected)
{
    return std::max({std::abs(qRed(shown) - expected[0]), std::abs(qGreen(shown) - expected[1]),
                     std::abs(qBlue(shown) - expected[2])});
}

QByteArray described(QRgb shown, const Premultiplied& expected)
{
    return QStringLiteral("shown %1, expected %2 %3 %4")
        .arg(QColor(shown).name())
        .arg(expected[0])
        .arg(expected[1])
        .arg(expected[2])
        .toUtf8();
}

struct SolidCount
{
    int window = 0;
    int other = 0; ///< Neither the window nor the blue background
};

SolidCount countSolid(const QImage& image, std::uint32_t argb)
{
    SolidCount count;
    for (int y = 0; y < image.height(); ++y) {
        for (int x = 0; x < image.width(); ++x) {
            const QRgb pixel = image.pixel(x, y);
            const bool isWindow = difference(pixel, premultiplied(argb)) <= 1.0;
            count.window += isWindow ? 1 : 0;
            count.other += !isWindow && difference(pixel, premultiplied(0xFF0000FFu)) > 1.0 ? 1 : 0;
        }
    }
    return count;
}

/// The pixels of a mix of the window and the background that are not at an edge of the window.
int countSeeThrough(const QImage& image, const Premultiplied& window, const Premultiplied& background)
{
    const auto isBackground = [&](int x, int y) {
        return x < 0 || y < 0 || x >= image.width() || y >= image.height()
            || difference(image.pixel(x, y), background) <= 1.0;
    };
    int count = 0;
    for (int y = 0; y < image.height(); ++y) {
        for (int x = 0; x < image.width(); ++x) {
            if (difference(image.pixel(x, y), window) <= 1.0 || isBackground(x, y)) {
                continue;
            }
            bool isEdge = false;
            for (int dy = -2; dy <= 2; ++dy) {
                for (int dx = -2; dx <= 2; ++dx) {
                    isEdge |= isBackground(x + dx, y + dy);
                }
            }
            count += isEdge ? 0 : 1;
        }
    }
    return count;
}

/// The light of a PQ value from 0 to 255, where 1.0 is 10000 nits, and back.
double lightOfPq(double value)
{
    const double e = std::pow(value / 255.0, 32.0 / 2523.0);
    return std::pow(std::max(e - 3424.0 / 4096.0, 0.0) / (2413.0 / 128.0 - 2392.0 / 128.0 * e), 16384.0 / 2610.0);
}

double pqOfLight(double light)
{
    const double y = std::pow(light, 2610.0 / 16384.0);
    return 255.0 * std::pow((3424.0 / 4096.0 + 2413.0 / 128.0 * y) / (1.0 + 2392.0 / 128.0 * y), 2523.0 / 32.0);
}

/// A popup of @p win at @p at.
struct TestPopup
{
    ColorSurface menu;
    xdg_surface* xdg = nullptr;
    xdg_popup* popup = nullptr;

    bool show(TestClient& client, Compositor& comp, const TestToplevel& win, const RectI& at, std::uint32_t argb)
    {
        if (!menu.create(client)) {
            return false;
        }
        xdg = xdg_wm_base_get_xdg_surface(client.xdgWmBase, menu.surface);
        static const xdg_surface_listener kAck{[](void*, xdg_surface* xs, std::uint32_t serial) {
            xdg_surface_ack_configure(xs, serial);
        }};
        xdg_surface_add_listener(xdg, &kAck, nullptr);
        xdg_positioner* const positioner = xdg_wm_base_create_positioner(client.xdgWmBase);
        xdg_positioner_set_size(positioner, at.width, at.height);
        xdg_positioner_set_anchor_rect(positioner, at.x, at.y, 1, 1);
        xdg_positioner_set_anchor(positioner, XDG_POSITIONER_ANCHOR_TOP_LEFT);
        xdg_positioner_set_gravity(positioner, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
        popup = xdg_surface_get_popup(xdg, win.xdgSurf, positioner);
        xdg_positioner_destroy(positioner);
        wl_surface_commit(menu.surface);
        pumpWayland(client.display, comp, 8);
        const bool shown = menu.show(client, at.width, at.height, argb);
        pumpWayland(client.display, comp, 8);
        return shown;
    }

    void destroy()
    {
        xdg_popup_destroy(popup);
        xdg_surface_destroy(xdg);
        wl_surface_destroy(menu.surface);
        menu.buffer.destroy();
    }
};

} // namespace

namespace {

OutputSpec specAt(const char* name, const RectI& rect)
{
    OutputSpec spec = makeOutputSpec(rect.width, rect.height);
    spec.name = name;
    spec.x = rect.x;
    spec.y = rect.y;
    spec.hasExplicitPosition = true;
    return spec;
}

OutputId outputAt(const Compositor& comp, std::int32_t x, std::int32_t y)
{
    for (const OutputId id : comp.outputs().ids()) {
        const RectI& rect = comp.outputs().hot(id)->logicalGeometry;
        if (rect.x == x && rect.y == y) {
            return id;
        }
    }
    return {};
}

} // namespace

// Without an animation pack, the parts of a window that have no view of their own follow the morph too. A subsurface
// stretches with the content, and a popup keeps its size.
void Phase12EffectsTest::morphMovesSubsurfacesAndPopups()
{
    MorphScene scene;
    Compositor& comp = scene.comp;
    TestClient& client = scene.client;
    QVERIFY(scene.init("phosphor-p12-parts", {makeOutputSpec(640, 480)}));
    TestToplevel win;
    QVERIFY(win.map(client, comp, 400, 300, 0xFFCC3344u));
    const ViewId vid = comp.views().ids().front();

    ColorSurface child;
    QVERIFY(child.create(client));
    wl_subsurface* const sub = wl_subcompositor_get_subsurface(client.subcompositor, child.surface, win.surface);
    wl_subsurface_set_position(sub, 100, 60);
    QVERIFY(child.show(client, 200, 120, 0xFFE02020u));
    wl_surface_commit(win.surface);

    ColorSurface menu;
    QVERIFY(menu.create(client));
    xdg_surface* const menuXdg = xdg_wm_base_get_xdg_surface(client.xdgWmBase, menu.surface);
    static const xdg_surface_listener kAck{[](void*, xdg_surface* xs, std::uint32_t serial) {
        xdg_surface_ack_configure(xs, serial);
    }};
    xdg_surface_add_listener(menuXdg, &kAck, nullptr);
    xdg_positioner* const positioner = xdg_wm_base_create_positioner(client.xdgWmBase);
    xdg_positioner_set_size(positioner, 50, 40);
    xdg_positioner_set_anchor_rect(positioner, 390, 30, 1, 1); // The popup reaches past the window.
    xdg_positioner_set_anchor(positioner, XDG_POSITIONER_ANCHOR_TOP_LEFT);
    xdg_positioner_set_gravity(positioner, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
    xdg_popup* const popup = xdg_surface_get_popup(menuXdg, win.xdgSurf, positioner);
    xdg_positioner_destroy(positioner);
    wl_surface_commit(menu.surface);
    pumpWayland(client.display, comp, 8);
    QVERIFY(menu.show(client, 50, 40, 0xFF20E020u));
    pumpWayland(client.display, comp, 8);

    // The client still draws its old size, and all of its content stretches to the shown frame.
    const RectI content{200, 160, 400, 300};
    const RectI target{200, 160, 200, 150};
    const LayoutCrossfadeState* const cf = scene.morph(vid, RectI{20, 20, 400, 300}, target);
    QVERIFY(cf != nullptr);
    const RectI shown = cf->interpolatedRect();
    QVERIFY(shown != cf->fromRect && shown != target);
    const OutputFramePlan plan = scene.plan(comp.outputs().ids().front());
    const SurfaceId menuId = scene.surfaceOf(menu.surface);
    QCOMPARE(drawnRect(plan, comp.views().hot(vid)->surface), shown);
    QCOMPARE(drawnRect(plan, scene.surfaceOf(child.surface)), stretchedIn(RectI{300, 220, 200, 120}, content, shown));
    const RectI point = stretchedIn(RectI{590, 190, 1, 1}, content, shown);
    QCOMPARE(drawnRect(plan, menuId), (RectI{point.x, point.y, 50, 40}));
    {
        // A frame that repaints only the shown popup draws it, although the popup at rest is somewhere else.
        const RectI at = drawnRect(plan, menuId);
        const RectI rest = comp.scene().globalGeometry(comp.surfaces().hot(menuId)->containerNode);
        const RectI around{at.x - 8, at.y - 8, at.width + 16, at.height + 16};
        QVERIFY(!(RectI{rest.x, rest.y, 50, 40}.intersects(around)));
        QCOMPARE(drawnRect(scene.plan(comp.outputs().ids().front(), at), menuId), at);
    }
    // The damage of each step covers the popup where it is shown.
    QVERIFY(comp.shownViewBounds(vid).intersected(drawnRect(plan, menuId)) == drawnRect(plan, menuId));

    {
        OutputDamageRing* const steps = comp.outputDamageRing(comp.outputs().ids().front());
        steps->commitFrame(1);
        (void)comp.advanceEffects(MorphScene::kStartNs + 90'000'000ULL);
        const RectI next = drawnRect(scene.plan(comp.outputs().ids().front()), menuId);
        QVERIFY(next != drawnRect(plan, menuId));
        OutputDamageRing::DamageList damage;
        steps->acquireBufferDamage(1, damage);
        QVERIFY(damage.coversRect(drawnRect(plan, menuId)));
        QVERIFY(damage.coversRect(next));
    }

    // The 2D transform takes the subsurface along as well.
    comp.cancelLayoutCrossfade(vid);
    comp.startViewTransform2D(vid, 0.5f, 0.5f, 0.5f, 200);
    (void)comp.advanceEffects(MorphScene::kStartNs);
    const OutputFramePlan scaled = scene.plan(comp.outputs().ids().front());
    const RectI window = drawnRect(scaled, comp.views().hot(vid)->surface);
    QVERIFY(window.width < content.width);
    const RectI childRect = drawnRect(scaled, scene.surfaceOf(child.surface));
    const RectI expected = stretchedIn(RectI{300, 220, 200, 120}, content, window);
    QCOMPARE_LE(std::abs(childRect.x - expected.x), 1);
    QCOMPARE_LE(std::abs(childRect.width - expected.width), 1);

    // A 3D transform takes the popup along, and its start and its end repaint the popup.
    (void)comp.advanceEffects(MorphScene::kStartNs + 300'000'000ULL);
    QVERIFY(comp.setViewGeometry(vid, RectI{20, 20, 60, 50}, false));
    comp.cancelLayoutCrossfade(vid);
    comp.applyCommits();
    OutputDamageRing* const ring = comp.outputDamageRing(comp.outputs().ids().front());
    const RectI menuRect = comp.scene().globalGeometry(comp.surfaces().hot(menuId)->containerNode);
    for (const bool active : {true, false}) {
        ring->commitFrame(1);
        QVERIFY(!ring->hasCurrentDamage());
        Transform3DState tr;
        tr.view = vid;
        tr.active = active;
        tr.translateY = 200.0f;
        comp.setViewTransform3D(vid, tr);
        OutputDamageRing::DamageList damage;
        ring->acquireBufferDamage(1, damage);
        QVERIFY(damage.coversRect(RectI{menuRect.x, menuRect.y, 50, 40}));
        QVERIFY(damage.coversRect(RectI{menuRect.x, menuRect.y + 200, 50, 40}));
    }

    xdg_popup_destroy(popup);
    xdg_surface_destroy(menuXdg);
    wl_surface_destroy(menu.surface);
    menu.buffer.destroy();
    wl_subsurface_destroy(sub);
    wl_surface_destroy(child.surface);
    child.buffer.destroy();
    win.destroy();
}

// A client that rounds its size (a terminal) commits a frame that is smaller than the target in the middle of a morph.
void Phase12EffectsTest::morphFollowsACommitOfAnotherSize()
{
    MorphScene scene;
    Compositor& comp = scene.comp;
    QVERIFY(scene.init("phosphor-p12-round", {makeOutputSpec(640, 480)}));
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 200, 150, 0xFFCC3344u, /*requestSsd=*/true));
    const ViewId vid = comp.views().ids().front();
    const RectI target{200, 160, 400, 300};
    const LayoutCrossfadeState* cf = scene.morph(vid, RectI{20, 40, 200, 150}, target);
    QVERIFY(cf != nullptr);
    // First the client draws its old size once more. The decorations at rest are around that size, and they still span
    // the frame that is shown.
    wl_surface_attach(win.surface, win.buf.buffer, 0, 0);
    wl_surface_damage_buffer(win.surface, 0, 0, 200, 150);
    wl_surface_commit(win.surface);
    pumpWayland(scene.client.display, comp, 6);
    QCOMPARE(comp.views().hot(vid)->geometry.width, 200);
    (void)comp.advanceEffects(MorphScene::kStartNs + 60'000'000ULL);
    {
        const RectI frame = comp.activeLayoutCrossfadeForView(vid)->interpolatedRect();
        const OutputFramePlan late = scene.plan(comp.outputs().ids().front());
        const auto title = std::ranges::find(late.draws, comp.views().hot(vid)->ssdTitleBarNode, &QuadDrawItem::node);
        QVERIFY(title != late.draws.end());
        QCOMPARE(title->dstPixels.x, frame.x);
        QCOMPARE(title->dstPixels.width, frame.width);
        QCOMPARE(drawnRect(late, comp.views().hot(vid)->surface), frame);
    }
    win.buf.destroy();
    QVERIFY(win.buf.create(scene.client.shm, 391, 290, 0xFFCC3344u, WL_SHM_FORMAT_ARGB8888));
    wl_surface_attach(win.surface, win.buf.buffer, 0, 0);
    wl_surface_damage_buffer(win.surface, 0, 0, 391, 290);
    wl_surface_commit(win.surface);
    pumpWayland(scene.client.display, comp, 6);
    const ViewHot* const vh = comp.views().hot(vid);
    QCOMPARE(vh->geometry.width, 391);
    comp.setClockOverrideNs(MorphScene::kStartNs + 60'000'000ULL);
    const RectI before = comp.activeLayoutCrossfadeForView(vid)->interpolatedRect();
    (void)comp.advanceEffects(MorphScene::kStartNs + 60'000'000ULL);
    cf = comp.activeLayoutCrossfadeForView(vid);
    QVERIFY(cf != nullptr);
    const RectI shown = cf->interpolatedRect();
    QCOMPARE(shown, before);
    QCOMPARE(cf->toRect, (RectI{200, 160, 391, 290}));
    const OutputFramePlan plan = scene.plan(comp.outputs().ids().front());
    QCOMPARE(drawnRect(plan, vh->surface), shown);
    // The title bar spans the shown frame, and its buttons keep their size at the right of it.
    const RectI titleAtRest = comp.scene().globalGeometry(vh->ssdTitleBarNode);
    const RectI closeAtRest = comp.scene().globalGeometry(vh->ssdBtnCloseNode);
    QCOMPARE(titleAtRest.width, 391);
    int found = 0;
    for (const QuadDrawItem& item : plan.draws) {
        if (item.node == vh->ssdTitleBarNode) {
            ++found;
            QCOMPARE(item.dstPixels, (RectI{shown.x, shown.y - titleAtRest.height, shown.width, titleAtRest.height}));
        } else if (item.node == vh->ssdBtnCloseNode) {
            ++found;
            QCOMPARE(item.dstPixels.width, closeAtRest.width);
            QCOMPARE(shown.right64() - item.dstPixels.right64(), vh->geometry.right64() - closeAtRest.right64());
        }
    }
    QCOMPARE(found, 2);
    win.destroy();
}

// The client still draws a window that is larger than the target. Its shadows keep their size around its content.
void Phase12EffectsTest::morphKeepsTheShadowsOfALateClient()
{
    MorphScene scene;
    Compositor& comp = scene.comp;
    QVERIFY(scene.init("phosphor-p12-late-large", {makeOutputSpec(640, 480)}));
    TestToplevel win;
    win.windowGeometry = RectI{10, 10, 400, 300};
    QVERIFY(win.map(scene.client, comp, 420, 320, 0xFFCC3344u));
    const ViewId vid = comp.views().ids().front();
    const LayoutCrossfadeState* const cf = scene.morph(vid, RectI{20, 20, 400, 300}, RectI{100, 100, 200, 150});
    QVERIFY(cf != nullptr);
    const RectI shown = cf->interpolatedRect();
    const OutputFramePlan plan = scene.plan(comp.outputs().ids().front());
    const SurfaceId surface = comp.views().hot(vid)->surface;
    const RectI content = shown;
    QCOMPARE(drawnRect(plan, surface), content.outset(10));
    const auto drawnAt = [&](const RectI& rect) {
        return std::ranges::any_of(plan.draws, [&](const QuadDrawItem& item) {
            return item.surface == surface && item.op == DrawOpKind::TexturedSurface && item.dstPixels == rect;
        });
    };
    QVERIFY(drawnAt(content));
    QVERIFY(drawnAt(RectI{content.x - 10, content.y - 10, 10, 10}));
    QVERIFY(drawnAt(RectI{content.x + content.width, content.y + content.height, 10, 10}));
    win.destroy();
}

// The two pictures of a late client are on each other in each frame. The content gets its own size before the end, and
// a new layout in between does not move it.
void Phase12EffectsTest::aLateClientGoesToItsOwnSizeWithoutAJump()
{
    MorphScene scene;
    Compositor& comp = scene.comp;
    QVERIFY(scene.init("phosphor-p12-late-steps", {makeOutputSpec(640, 480)}));
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 200, 150, 0xFFCC3344u));
    const ViewId vid = comp.views().ids().front();
    const OutputId out = comp.outputs().ids().front();
    const SurfaceId surface = comp.views().hot(vid)->surface;
    QVERIFY(scene.morph(vid, RectI{20, 20, 200, 150}, RectI{200, 160, 400, 300}, 0) != nullptr);
    const auto snapshotRect = [](const OutputFramePlan& plan) {
        const auto it = std::ranges::find(plan.draws, DrawOpKind::ExternalTexture, &QuadDrawItem::op);
        return it == plan.draws.end() ? RectI{} : it->dstPixels;
    };
    RectI last{20, 20, 200, 150};
    for (std::uint64_t ms = 2; ms < 200; ms += 2) {
        (void)comp.advanceEffects(MorphScene::kStartNs + ms * 1'000'000ULL);
        const OutputFramePlan plan = scene.plan(out);
        const RectI live = drawnRect(plan, surface);
        const RectI old = snapshotRect(plan);
        QCOMPARE_LE(std::abs(live.width - old.width) + std::abs(live.height - old.height), 2);
        QCOMPARE_LE(std::abs(live.width - last.width), 20);
        last = live;
        if (ms == 120) {
            // A morph that replaces this one starts with the content where it is.
            QVERIFY(comp.setViewGeometry(vid, RectI{100, 100, 300, 220}, false));
            const RectI start = drawnRect(scene.plan(out), surface);
            QCOMPARE_LE(std::abs(start.x - live.x) + std::abs(start.width - live.width), 2);
            comp.cancelLayoutCrossfade(vid);
            QVERIFY(comp.setViewGeometry(vid, RectI{20, 20, 200, 150}, false));
            comp.cancelLayoutCrossfade(vid);
            QVERIFY(comp.setViewGeometry(vid, RectI{200, 160, 400, 300}, false));
            (void)comp.advanceEffects(MorphScene::kStartNs + ms * 1'000'000ULL);
            last = drawnRect(scene.plan(out), surface);
        }
    }
    QCOMPARE_LE(std::abs(last.width - 200), 4);
    QCOMPARE_LE(std::abs(last.height - 150), 4);
    win.destroy();
}

// Something else than setViewGeometry() moves the window in the middle of a morph: a layout transaction, an X11 client,
// a commit of a rounded size. The window goes to the new place from where it is shown.
void Phase12EffectsTest::morphBendsToATargetThatChanges()
{
    const RectI target{600, 700, 391, 290};
    // -0.1 is a curve that swings back first, and 1.01 is a spring that swings past its end.
    for (const float at : {-0.1f, 0.2f, 0.5f, 0.6f, 0.95f, 1.0f, 1.01f}) {
        LayoutCrossfadeState cf;
        cf.active = true;
        cf.fromRect = RectI{0, 0, 200, 100};
        cf.toRect = RectI{1000, 500, 400, 300};
        QVERIFY(cf.applyProgress(at, true));
        const RectI shown = cf.interpolatedRect();
        const RectI end = cf.pathEnd();
        cf.glideTo(target);
        // A pack has its own curve between the start and the end of the path. All three stay, so it draws the same.
        QCOMPARE(cf.fromRect, (RectI{0, 0, 200, 100}));
        QCOMPARE(cf.pathEnd(), end);
        QCOMPARE(cf.progress, at);
        QCOMPARE(cf.interpolatedRect(), shown);
        // The same is true for a second change in the middle of the glide.
        cf.applyGlide(0.4f, true);
        const RectI middle = cf.pathEnd();
        QVERIFY(middle != end && middle != target);
        cf.glideTo(RectI{20, 30, 500, 60});
        QCOMPARE(cf.pathEnd(), middle);
        cf.applyGlide(1.0f, false);
        QVERIFY(cf.applyProgress(1.0f, true));
        QCOMPARE(cf.interpolatedRect(), (RectI{20, 30, 500, 60}));
    }

    MorphScene scene;
    Compositor& comp = scene.comp;
    QVERIFY(scene.init("phosphor-p12-bend", {makeOutputSpec(640, 480)}));
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 100, 80, 0xFFCC3344u));
    const ViewId vid = comp.views().ids().front();
    const SurfaceId surface = comp.views().hot(vid)->surface;
    const OutputId out = comp.outputs().ids().front();
    const RectI last{100, 380, 100, 80};
    const RectI first{500, 0, 100, 80};
    for (const std::uint64_t ms : {10, 60, 180}) {
        QVERIFY(scene.morph(vid, RectI{0, 0, 100, 80}, first, ms) != nullptr);
        const RectI shown = drawnRect(scene.plan(out), surface);
        comp.setClockOverrideNs(MorphScene::kStartNs + ms * 1'000'000ULL);
        comp.applyTransactionViewGeometry(vid, last, false, 0);
        // The window goes on from where it is, in small steps, and it ends at the new place.
        RectI at = shown;
        for (std::uint64_t t = ms; t < ms + 400; t += 2) {
            comp.setClockOverrideNs(MorphScene::kStartNs + t * 1'000'000ULL);
            (void)comp.advanceEffects(MorphScene::kStartNs + t * 1'000'000ULL);
            const RectI now = drawnRect(scene.plan(out), surface);
            QCOMPARE_LE(std::abs(now.x - at.x), 20);
            QCOMPARE_LE(std::abs(now.y - at.y), 20);
            QCOMPARE(now.width, 100);
            at = now;
        }
        QCOMPARE(at, last);
        QVERIFY(comp.activeLayoutCrossfadeForView(vid) == nullptr);
        comp.setClockOverrideNs(MorphScene::kStartNs);
        EffectsConfig fx = comp.effectsConfig();
        fx.animationsEnabled = false;
        comp.setEffectsConfig(fx);
    }
    // The compositor gives the window its old size back. That is a new target, and not a late commit.
    QVERIFY(scene.morph(vid, RectI{0, 0, 100, 80}, RectI{0, 0, 300, 240}, 10) != nullptr);
    comp.applyTransactionViewGeometry(vid, RectI{0, 0, 100, 80}, false, 0);
    (void)comp.advanceEffects(MorphScene::kStartNs + 10'000'000ULL);
    QCOMPARE(comp.activeLayoutCrossfadeForView(vid)->toRect, (RectI{0, 0, 100, 80}));
    win.destroy();
}

// A window next to one that the user resizes gets a new place with each step. A morph that still runs must end in time,
// and must not trail behind the edge that the user holds.
void Phase12EffectsTest::aMorphNextToAResizedWindowEnds()
{
    MorphScene scene;
    Compositor& comp = scene.comp;
    QVERIFY(scene.init("phosphor-p12-resize-step", {makeOutputSpec(1280, 480)}));
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 100, 80, 0xFFCC3344u));
    const ViewId vid = comp.views().ids().front();
    QVERIFY(scene.morph(vid, RectI{0, 0, 100, 80}, RectI{200, 0, 100, 80}, 40) != nullptr);
    // The size stays, so each transaction applies at once.
    for (std::uint64_t ms = 40; ms <= 240; ms += 4) {
        const std::uint64_t nowNs = MorphScene::kStartNs + ms * 1'000'000ULL;
        comp.setClockOverrideNs(nowNs);
        LayoutTransactionTarget target;
        target.view = vid;
        target.targetGeometry = RectI{200 + static_cast<std::int32_t>(ms), 0, 100, 80};
        target.resizing = true;
        (void)comp.layoutTransactions().beginTransaction(comp, std::span(&target, 1), nowNs, 1'000'000ULL);
        (void)comp.layoutTransactions().tryComplete(comp, nowNs + 2'000'000ULL);
        QCOMPARE(comp.views().hot(vid)->geometry.x, target.targetGeometry.x);
        (void)comp.advanceEffects(nowNs);
        const LayoutCrossfadeState* const cf = comp.activeLayoutCrossfadeForView(vid);
        QCOMPARE(cf != nullptr, ms < 200);
        if (cf) {
            QCOMPARE(cf->toRect, target.targetGeometry);
            QVERIFY(!cf->gliding);
        }
    }
    win.destroy();
}

void Phase12EffectsTest::aSecondSizeKeepsTheLiveContent_data()
{
    QTest::addColumn<RectI>("second");
    QTest::addColumn<int>("changeMs");
    QTest::newRow("smaller") << RectI{20, 20, 200, 150} << 80;
    QTest::newRow("larger") << RectI{0, 0, 600, 450} << 80;
    // The path ends before the client answers.
    QTest::newRow("near the end") << RectI{200, 160, 420, 310} << 192;
}

// The client drew the size of the first target, and then gets another size. Its content fills the shown window all the
// time, also when it draws the first size once more.
void Phase12EffectsTest::aSecondSizeKeepsTheLiveContent()
{
    QFETCH(RectI, second);
    QFETCH(int, changeMs);
    const auto change = static_cast<std::uint64_t>(changeMs);
    MorphScene scene;
    Compositor& comp = scene.comp;
    QVERIFY(scene.init("phosphor-p12-second-size", {makeOutputSpec(640, 480)}));
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 200, 150, 0xFFCC3344u));
    const ViewId vid = comp.views().ids().front();
    const OutputId out = comp.outputs().ids().front();
    const ViewHot* const vh = comp.views().hot(vid);
    const auto draw = [&](std::int32_t width, std::int32_t height) {
        if (win.buf.width != width) {
            win.buf.destroy();
            QVERIFY(win.buf.create(scene.client.shm, width, height, 0xFFCC3344u, WL_SHM_FORMAT_ARGB8888));
        }
        wl_surface_attach(win.surface, win.buf.buffer, 0, 0);
        wl_surface_damage_buffer(win.surface, 0, 0, width, height);
        wl_surface_commit(win.surface);
        pumpWayland(scene.client.display, comp, 6);
    };
    QVERIFY(scene.morph(vid, RectI{20, 20, 200, 150}, RectI{200, 160, 400, 300}, 20) != nullptr);
    pumpWayland(scene.client.display, comp, 6);
    draw(400, 300);
    RectI last;
    for (std::uint64_t ms = 40; ms < 480; ms += 4) {
        const std::uint64_t nowNs = MorphScene::kStartNs + ms * 1'000'000ULL;
        comp.setClockOverrideNs(nowNs);
        if (ms == change) {
            QVERIFY(comp.setViewGeometry(vid, second, false));
            // This frame is from before the client reads the second size.
            draw(400, 300);
            QCOMPARE(vh->geometry.width, 400);
        } else if (ms == change + 48) {
            // In the last row, the path is at its end, and the window still goes to the second size.
            draw(second.width, second.height);
        }
        (void)comp.advanceEffects(nowNs);
        const LayoutCrossfadeState* const cf = comp.activeLayoutCrossfadeForView(vid);
        const RectI shown = cf ? cf->interpolatedRect() : vh->geometry;
        if (cf) {
            QCOMPARE(cf->toRect, ms < change ? (RectI{200, 160, 400, 300}) : second);
        }
        const RectI drawn = drawnRect(scene.plan(out), vh->surface);
        QCOMPARE_LE(std::abs(drawn.width - shown.width) + std::abs(drawn.height - shown.height), 2);
        if (!last.isEmpty()) {
            QCOMPARE_LE(std::abs(drawn.width - last.width), 20);
        }
        last = drawn;
    }
    QVERIFY(comp.activeLayoutCrossfadeForView(vid) == nullptr);
    QCOMPARE(last, second);
    win.destroy();
}

// A layout transaction ends without the client, and the crop starts in the middle of a morph. The content keeps its
// scale in that frame, nothing reaches past the shown frame, and the window ends with its own pixels in the new frame.
void Phase12EffectsTest::aCropInAMorphStaysAtTheShownFrame()
{
    MorphScene scene;
    Compositor& comp = scene.comp;
    QVERIFY(scene.init("phosphor-p12-crop-morph", {makeOutputSpec(1280, 720)}));
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 600, 400, 0xFFCC3344u));
    const ViewId vid = comp.views().ids().front();
    const OutputId out = comp.outputs().ids().front();
    const ViewHot* const vh = comp.views().hot(vid);
    QVERIFY(scene.morph(vid, RectI{0, 0, 600, 400}, RectI{400, 200, 600, 400}, 40) != nullptr);
    // How many pixels of the window one pixel of the output has.
    const auto density = [&](const OutputFramePlan& plan) {
        const auto draw = std::ranges::find(plan.draws, vh->surface, &QuadDrawItem::surface);
        return draw == plan.draws.end() ? 0.0 : (draw->srcUv[2] - draw->srcUv[0]) * 600.0 / draw->dstPixels.width;
    };
    double last = density(scene.plan(out));
    QCOMPARE_LE(std::abs(last - 1.0), 0.01);
    for (std::uint64_t ms = 40; ms < 300; ms += 4) {
        const std::uint64_t nowNs = MorphScene::kStartNs + ms * 1'000'000ULL;
        comp.setClockOverrideNs(nowNs);
        if (ms == 60) {
            comp.applyTransactionViewGeometry(vid, RectI{400, 200, 300, 200}, /*cropLateClient=*/true, 1);
        }
        (void)comp.advanceEffects(nowNs);
        const LayoutCrossfadeState* const cf = comp.activeLayoutCrossfadeForView(vid);
        const RectI shown = cf ? cf->interpolatedRect() : vh->geometry;
        const OutputFramePlan plan = scene.plan(out);
        const RectI drawn = drawnRect(plan, vh->surface);
        QCOMPARE_LE(std::abs(drawn.x - shown.x) + std::abs(drawn.y - shown.y), 2);
        QCOMPARE_LE(std::abs(drawn.width - shown.width) + std::abs(drawn.height - shown.height), 4);
        const double now = density(plan);
        QCOMPARE_LE(std::abs(now - last), 0.25);
        last = now;
        const auto old = std::ranges::find(plan.draws, DrawOpKind::ExternalTexture, &QuadDrawItem::op);
        if (ms >= 60 && old != plan.draws.end()) {
            QCOMPARE(old->cropPixels.intersected(old->dstPixels), old->dstPixels.intersected(shown));
        }
    }
    QVERIFY(comp.activeLayoutCrossfadeForView(vid) == nullptr);
    QCOMPARE(drawnRect(scene.plan(out), vh->surface), (RectI{400, 200, 300, 200}));
    QCOMPARE_LE(std::abs(last - 1.0), 0.01);
    win.destroy();
}

// The crop moves only for the draws. A click beside the cropped frame does not go to the window, and the surface does
// not enter an output that its frame does not reach.
void Phase12EffectsTest::aCropInAMorphKeepsTheInputAndTheOutputs_data()
{
    QTest::addColumn<RectI>("windowGeometry");
    QTest::newRow("no shadow") << RectI{0, 0, 600, 400};
    QTest::newRow("client shadow") << RectI{10, 6, 600, 400};
}

void Phase12EffectsTest::aCropInAMorphKeepsTheInputAndTheOutputs()
{
    QFETCH(RectI, windowGeometry);
    MorphScene scene;
    Compositor& comp = scene.comp;
    QVERIFY(scene.init("phosphor-p12-crop-input", {specAt("A", {0, 0, 1280, 720}), specAt("B", {1280, 0, 640, 480})}));
    TestToplevel win;
    win.windowGeometry = windowGeometry;
    QVERIFY(win.map(scene.client, comp, 600 + 2 * windowGeometry.x, 400 + 2 * windowGeometry.y, 0xFFCC3344u));
    const ViewId vid = comp.views().ids().front();
    const SurfaceId surface = comp.views().hot(vid)->surface;
    QVERIFY(scene.morph(vid, RectI{0, 0, 600, 400}, RectI{100, 200, 600, 400}, 40) != nullptr);
    // 600 pixels of content would reach the second output from here. The frame of 300 does not.
    comp.applyTransactionViewGeometry(vid, RectI{900, 200, 300, 200}, /*cropLateClient=*/true, 1);
    comp.setClockOverrideNs(MorphScene::kStartNs + 60'000'000ULL);
    (void)comp.advanceEffects(MorphScene::kStartNs + 60'000'000ULL);
    QVERIFY(comp.activeLayoutCrossfadeForView(vid) != nullptr);
    double localX = 0.0;
    double localY = 0.0;
    QCOMPARE(comp.surfaceAt(1000.0, 250.0, localX, localY), surface);
    QVERIFY(comp.surfaceAt(1250.0, 250.0, localX, localY) != surface);
    // The shadow of the client is outside its frame, and the crop hides it.
    QCOMPARE(comp.surfaceAt(1195.0, 250.0, localX, localY), surface);
    QVERIFY(comp.surfaceAt(895.0, 250.0, localX, localY) != surface);
    const RectI shown = comp.activeLayoutCrossfadeForView(vid)->interpolatedRect();
    const RectI drawn = drawnRect(scene.plan(outputAt(comp, 0, 0)), surface);
    QCOMPARE_LE(std::abs(drawn.x - shown.x) + std::abs(drawn.y - shown.y), 2);
    QCOMPARE_LE(std::abs(drawn.width - shown.width) + std::abs(drawn.height - shown.height), 4);
    updateGlobalSurfaceVisibility(comp);
    QCOMPARE(comp.surfaces().hot(surface)->committed.activeOutputsMask,
             std::uint64_t{1} << comp.outputs().hot(outputAt(comp, 0, 0))->bitIndex);
    // A new geometry without a morph has the crop at its own frame.
    QVERIFY(comp.setViewGeometry(vid, RectI{100, 100, 500, 400}, false, false, /*skipAnimation=*/true));
    QVERIFY(comp.activeLayoutCrossfadeForView(vid) == nullptr);
    QCOMPARE(drawnRect(scene.plan(outputAt(comp, 0, 0)), surface), (RectI{100, 100, 500, 400}));
    win.destroy();
}

// The path of a cropped morph is over, and its end still glides. A new morph starts with the part of the content that
// the window shows then, in the snapshot and in the live window.
void Phase12EffectsTest::aMorphAfterACroppedOneShowsTheSameContent_data()
{
    QTest::addColumn<RectI>("windowGeometry");
    QTest::newRow("no shadow") << RectI{0, 0, 600, 400};
    QTest::newRow("client shadow") << RectI{10, 6, 600, 400};
}

void Phase12EffectsTest::aMorphAfterACroppedOneShowsTheSameContent()
{
    QFETCH(RectI, windowGeometry);
    MorphScene scene;
    Compositor& comp = scene.comp;
    QVERIFY(scene.init("phosphor-p12-crop-next", {makeOutputSpec(1280, 720)}));
    TestToplevel win;
    win.windowGeometry = windowGeometry;
    QVERIFY(win.map(scene.client, comp, 600 + 2 * windowGeometry.x, 400 + 2 * windowGeometry.y, 0xFFCC3344u));
    const ViewId vid = comp.views().ids().front();
    QVERIFY(scene.morph(vid, RectI{0, 0, 600, 400}, RectI{400, 200, 600, 400}, 40) != nullptr);
    for (const std::uint64_t ms : {120, 204, 212}) {
        const std::uint64_t nowNs = MorphScene::kStartNs + ms * 1'000'000ULL;
        comp.setClockOverrideNs(nowNs);
        if (ms == 120) {
            comp.applyTransactionViewGeometry(vid, RectI{400, 200, 300, 200}, /*cropLateClient=*/true, 1);
        }
        (void)comp.advanceEffects(nowNs);
    }
    const LayoutCrossfadeState* cf = comp.activeLayoutCrossfadeForView(vid);
    QVERIFY(cf != nullptr && cf->pathDone);
    const double shownPixels = 600.0 / cf->liveShareX;
    QVERIFY(shownPixels > 310.0 && shownPixels < 590.0);
    QVERIFY(comp.setViewGeometry(vid, RectI{100, 100, 320, 210}, false));
    cf = comp.activeLayoutCrossfadeForView(vid);
    QVERIFY(cf != nullptr && !cf->pathDone);
    QCOMPARE(scene.clipAtCapture.x, windowGeometry.x);
    QCOMPARE(scene.clipAtCapture.y, windowGeometry.y);
    QCOMPARE_LE(std::abs(scene.clipAtCapture.width - shownPixels), 1.0);
    QCOMPARE_LE(std::abs(cf->contentWidth / cf->shownShareX - shownPixels), 1.0);
    QCOMPARE_LE(std::abs(600.0 / cf->liveShareX - shownPixels), 1.0);
    win.destroy();
}

// The client answers in the middle of the morph, so its crop ends. The old picture still ends at the shown frame.
void Phase12EffectsTest::aSnapshotKeepsTheCropAfterTheClientAnswers()
{
    MorphScene scene;
    Compositor& comp = scene.comp;
    QVERIFY(scene.init("phosphor-p12-crop-end", {makeOutputSpec(1280, 720)}));
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 600, 400, 0xFFCC3344u));
    const ViewId vid = comp.views().ids().front();
    const OutputId out = comp.outputs().ids().front();
    const ViewHot* const vh = comp.views().hot(vid);
    QVERIFY(scene.morph(vid, RectI{0, 0, 600, 400}, RectI{400, 200, 600, 400}, 40) != nullptr);
    int checked = 0;
    for (std::uint64_t ms = 40; ms < 300; ms += 4) {
        const std::uint64_t nowNs = MorphScene::kStartNs + ms * 1'000'000ULL;
        comp.setClockOverrideNs(nowNs);
        if (ms == 60) {
            comp.applyTransactionViewGeometry(vid, RectI{400, 200, 300, 200}, /*cropLateClient=*/true, 1);
        } else if (ms == 80) {
            pumpWayland(scene.client.display, comp, 6);
            win.buf.destroy();
            QVERIFY(win.buf.create(scene.client.shm, 300, 200, 0xFFCC3344u, WL_SHM_FORMAT_ARGB8888));
            wl_surface_attach(win.surface, win.buf.buffer, 0, 0);
            wl_surface_damage_buffer(win.surface, 0, 0, 300, 200);
            wl_surface_commit(win.surface);
            pumpWayland(scene.client.display, comp, 6);
            QVERIFY(!vh->croppedLateClient);
        }
        (void)comp.advanceEffects(nowNs);
        const LayoutCrossfadeState* const cf = comp.activeLayoutCrossfadeForView(vid);
        const OutputFramePlan plan = scene.plan(out);
        const auto old = std::ranges::find(plan.draws, DrawOpKind::ExternalTexture, &QuadDrawItem::op);
        if (cf && ms >= 80 && old != plan.draws.end()) {
            QCOMPARE(old->cropPixels.intersected(old->dstPixels), old->dstPixels.intersected(cf->interpolatedRect()));
            ++checked;
        }
    }
    QVERIFY(checked > 5);
    QCOMPARE(drawnRect(scene.plan(out), vh->surface), (RectI{400, 200, 300, 200}));
    win.destroy();
}

// The workspace shows the window only in a part of the output. The old picture of a cropped window is in that part and
// in the shown frame, also when the two do not meet, and when a transform scales or tilts the window.
void Phase12EffectsTest::aCroppedSnapshotStaysInTheFrameAndTheWorkspace_data()
{
    QTest::addColumn<int>("transform");
    QTest::addColumn<double>("outputScale");
    QTest::newRow("no transform") << 0 << 1.0;
    QTest::newRow("no transform, fractional output") << 0 << 1.5;
    QTest::newRow("scaled") << 2 << 1.0;
    QTest::newRow("scaled, fractional output") << 2 << 1.5;
    QTest::newRow("tilted") << 3 << 1.0;
    QTest::newRow("tilted, fractional output") << 3 << 1.5;
}

void Phase12EffectsTest::aCroppedSnapshotStaysInTheFrameAndTheWorkspace()
{
    QFETCH(int, transform);
    QFETCH(double, outputScale);
    MorphScene scene;
    Compositor& comp = scene.comp;
    OutputSpec spec =
        makeOutputSpec(static_cast<std::int32_t>(1280 * outputScale), static_cast<std::int32_t>(720 * outputScale));
    spec.scale = outputScale;
    QVERIFY(scene.init("phosphor-p12-crop-part", {spec}));
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 600, 400, 0xFFCC3344u));
    const ViewId vid = comp.views().ids().front();
    const OutputId out = comp.outputs().ids().front();
    // The tilted window stays in the workspace, because the old picture gets wider than the frame only near the end.
    const RectI workspace = transform == 3 ? RectI{8, 0, 1264, 720} : RectI{640, 0, 640, 720};
    const RectI outputRect = comp.outputs().hot(out)->logicalGeometry;
    QCOMPARE(outputRect.width, 1280);
    const auto pixels = [&](const RectI& rect) {
        return logicalToOutputPixelsUnclamped(rect, outputRect, outputScale);
    };
    QVERIFY(scene.morph(vid, RectI{660, 200, 600, 400}, RectI{100, 200, 600, 400}, 20) != nullptr);
    comp.setClockOverrideNs(MorphScene::kStartNs + 20'000'000ULL);
    comp.applyTransactionViewGeometry(vid, RectI{100, 200, 300, 200}, /*cropLateClient=*/true, 1);
    if (transform == 2) {
        comp.startViewTransform2D(vid, 0.5f, 0.5f, 0.5f, 400);
    }
    int inside = 0;
    int outside = 0;
    int cut = 0;
    for (std::uint64_t ms = 24; ms < 200; ms += 4) {
        const std::uint64_t nowNs = MorphScene::kStartNs + ms * 1'000'000ULL;
        comp.setClockOverrideNs(nowNs);
        if (transform == 3) {
            Transform3DState tr;
            tr.view = vid;
            tr.active = true;
            tr.rotateYDeg = 30.0f;
            comp.setViewTransform3D(vid, tr);
        }
        (void)comp.advanceEffects(nowNs);
        QVERIFY(comp.scene().setCrop(comp.views().hot(vid)->viewRootNode, workspace));
        const LayoutCrossfadeState* const cf = comp.activeLayoutCrossfadeForView(vid);
        QVERIFY(cf != nullptr);
        const RectI frame = cf->interpolatedRect();
        const RectI canvas = cf->interpolatedCanvasRect();
        const Transform2DState* const tr2d = comp.activeTransform2DForView(vid);
        const RectI shown = tr2d ? tr2d->apply(frame, frame) : frame;
        const OutputFramePlan plan = scene.plan(out);
        for (const QuadDrawItem& draw : plan.draws) {
            if (draw.externalTextureId == 0) {
                continue;
            }
            QVERIFY(!draw.cropPixels.isEmpty());
            if (transform == 3) {
                QCOMPARE(draw.op, DrawOpKind::Quad3D);
                QCOMPARE(draw.cropPixels, pixels(workspace));
                const RectI part = canvas.intersected(frame);
                cut += part != canvas ? 1 : 0;
                QCOMPARE(draw.dstPixels, pixels(part));
                QCOMPARE_LE(std::abs((draw.srcUv[2] - draw.srcUv[0]) * canvas.width - part.width), 0.01);
                QCOMPARE_LE(std::abs((draw.srcUv[3] - draw.srcUv[1]) * canvas.height - part.height), 0.01);
            } else {
                QCOMPARE(draw.cropPixels, pixels(shown.intersected(workspace)));
            }
            ++inside;
        }
        outside += !shown.intersects(workspace) && canvas.right64() > workspace.x ? 1 : 0;
    }
    QVERIFY(inside > 0);
    if (transform == 0) {
        QVERIFY(outside > 0);
    } else if (transform == 3) {
        QVERIFY(cut > 0);
    }
    win.destroy();
}

// The client of a cropped X11 window gives the window another size. The crop is at the new frame at once.
void Phase12EffectsTest::aCropFollowsAnX11ClientThatResizes()
{
    MorphScene scene;
    Compositor& comp = scene.comp;
    QVERIFY(scene.init("phosphor-p12-crop-x11", {makeOutputSpec(1280, 720)}));
    wl_surface* const surface = wl_compositor_create_surface(scene.client.compositor);
    pumpWayland(scene.client.display, comp, 6);
    const SurfaceId surfaceId = scene.surfaceOf(surface);
    QVERIFY(surfaceId.isValid());
    const ViewId vid =
        comp.createXwaylandView(surfaceId, RectI{100, 100, 600, 400}, "X11", "org.test.x11", ViewSizeHints{});
    ShmClientBuffer buf;
    QVERIFY(buf.create(scene.client.shm, 600, 400, 0xFFCC3344u, WL_SHM_FORMAT_ARGB8888));
    wl_surface_attach(surface, buf.buffer, 0, 0);
    wl_surface_damage_buffer(surface, 0, 0, 600, 400);
    wl_surface_commit(surface);
    pumpWayland(scene.client.display, comp, 6);
    comp.setXwaylandViewMapped(vid, true);
    comp.updateXwaylandViewGeometryFromClient(vid, RectI{100, 100, 300, 200});
    comp.cropViewUntilLayoutCompletes(vid);
    const auto clip = [&] {
        return comp.scene().hot(comp.surfaces().hot(surfaceId)->containerNode)->childClipLocalGeometry;
    };
    QCOMPARE(clip(), (RectI{0, 0, 300, 200}));
    comp.updateXwaylandViewGeometryFromClient(vid, RectI{100, 100, 500, 300});
    QCOMPARE(clip(), (RectI{0, 0, 500, 300}));
    comp.updateXwaylandViewGeometryFromClient(vid, RectI{100, 100, 700, 500});
    QVERIFY(!comp.views().hot(vid)->croppedLateClient);

    // A layout that gave the window a second target crops it until the end, because a commit of the first target can
    // still come. A move by the client does not end that crop.
    XwaylandHooks hooks;
    // The client is told of the new size, and its answer comes later.
    hooks.onBeginTransactionConfigure = [](void*, ViewId, const RectI&, bool, std::uint64_t* serial) {
        *serial = 1;
        return true;
    };
    comp.setXwaylandHooks(hooks);
    const auto noHooks = qScopeGuard([&] {
        comp.setXwaylandHooks(XwaylandHooks{});
    });
    const LayoutTransactionTarget target{vid, RectI{100, 100, 800, 600}, false};
    QVERIFY(comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1), 5'000'000'000ULL) != 0);
    QVERIFY(comp.layoutTransactions().retarget(comp, vid, RectI{100, 100, 750, 550}, comp.currentMonotonicNs()));
    QVERIFY(comp.views().hot(vid)->croppedLateClient);
    comp.updateXwaylandViewGeometryFromClient(vid, RectI{120, 100, 650, 450});
    QVERIFY(comp.views().hot(vid)->croppedLateClient);
    QCOMPARE(clip(), (RectI{0, 0, 650, 450}));
    comp.destroyXwaylandView(vid);
    wl_surface_destroy(surface);
    buf.destroy();
}

// A capture can come between a new target and the next step of the morph. The old picture is still in its place.
void Phase12EffectsTest::aSnapshotStaysWhenTheTargetChanges()
{
    MorphScene scene;
    Compositor& comp = scene.comp;
    QVERIFY(scene.init("phosphor-p12-snapshot-place", {makeOutputSpec(1280, 720)}));
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 200, 150, 0xFFCC3344u));
    const ViewId vid = comp.views().ids().front();
    const OutputId out = comp.outputs().ids().front();
    const auto pictureRect = [&] {
        RectI bounds;
        const OutputFramePlan plan = scene.plan(out);
        for (const QuadDrawItem& item : plan.draws) {
            if (item.op == DrawOpKind::ExternalTexture) {
                bounds = bounds.united(item.dstPixels);
            }
        }
        return bounds;
    };
    QVERIFY(scene.morph(vid, RectI{0, 0, 200, 150}, RectI{600, 200, 400, 300}, 60) != nullptr);
    comp.setClockOverrideNs(MorphScene::kStartNs + 60'000'000ULL);
    const RectI before = pictureRect();
    QCOMPARE(before, comp.activeLayoutCrossfadeForView(vid)->interpolatedCanvasRect());
    QVERIFY(comp.setViewGeometry(vid, RectI{100, 400, 300, 200}, false));
    QCOMPARE(pictureRect(), before);
    win.destroy();
}

// The window is still on the first output. The second output, where the window goes, has nothing new to draw.
void Phase12EffectsTest::aMorphDamagesOnlyWhereItIsShown()
{
    MorphScene scene;
    Compositor& comp = scene.comp;
    QVERIFY(scene.init("phosphor-p12-damage-place", {specAt("A", {0, 0, 640, 480}), specAt("B", {640, 0, 640, 480})}));
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 100, 80, 0xFFCC3344u));
    const ViewId vid = comp.views().ids().front();
    QVERIFY(scene.morph(vid, RectI{20, 20, 100, 80}, RectI{1000, 20, 100, 80}, 4) != nullptr);
    OutputDamageRing* const onA = comp.outputDamageRing(outputAt(comp, 0, 0));
    OutputDamageRing* const onB = comp.outputDamageRing(outputAt(comp, 640, 0));
    bool reached = false;
    for (std::uint64_t ms = 8; ms < 260; ms += 4) {
        onA->commitFrame(1);
        onB->commitFrame(1);
        const LayoutCrossfadeState* cf = comp.activeLayoutCrossfadeForView(vid);
        if (!cf) {
            break;
        }
        const RectI before = cf->interpolatedRect();
        const std::uint64_t nowNs = MorphScene::kStartNs + ms * 1'000'000ULL;
        comp.setClockOverrideNs(nowNs);
        (void)comp.advanceEffects(nowNs);
        cf = comp.activeLayoutCrossfadeForView(vid);
        const RectI after = cf ? cf->interpolatedRect() : comp.views().hot(vid)->geometry;
        QCOMPARE(onA->hasCurrentDamage(), before.x < 640);
        QCOMPARE(onB->hasCurrentDamage(), after.right64() > 640);
        reached |= after.right64() > 640;
    }
    QVERIFY(reached);
    win.destroy();
}

// The old picture has a wide shadow that the live window does not have. At the end of the path, only that shadow
// reaches the next output. The pack can draw it there on each step, so that output has the draw and the damage.
void Phase12EffectsTest::aPackShowsALargerOldPictureOnTheNextOutput()
{
    MorphScene scene;
    Compositor& comp = scene.comp;
    QVERIFY(scene.init("phosphor-p12-old-shadow", {specAt("A", {0, 0, 320, 240}), specAt("B", {320, 0, 320, 240})}));
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 100, 80, 0xFFCC3344u));
    const ViewId vid = comp.views().ids().front();
    const SurfaceId surface = comp.views().hot(vid)->surface;
    scene.capture.textureId = 77;
    scene.capture.frameRect = RectI{60, 60, 100, 80};
    scene.capture.canvasRect = RectI{20, 20, 180, 160};
    scene.capture.isComposite = true;
    QVERIFY(scene.morph(vid, RectI{60, 60, 100, 80}, RectI{205, 60, 100, 80}, 8) != nullptr);
    comp.setLayoutCrossfadeDrawnByPack(vid, true);
    const OutputId next = outputAt(comp, 320, 0);
    OutputDamageRing* const ring = comp.outputDamageRing(next);
    ring->commitFrame(1);
    (void)comp.advanceEffects(MorphScene::kStartNs + 12'000'000ULL);
    const LayoutCrossfadeState* const cf = comp.activeLayoutCrossfadeForView(vid);
    QVERIFY(cf != nullptr);
    QVERIFY(cf->interpolatedCanvasRect().right64() < 320);
    QVERIFY(comp.morphTexture(*cf).roundedOut().right64() < 320);
    QCOMPARE(cf->canvasRectFor(cf->pathEnd()).right(), 345);
    QVERIFY(ring->hasCurrentDamage());
    const OutputFramePlan plan = scene.plan(next);
    QVERIFY(std::ranges::any_of(plan.draws, [&](const QuadDrawItem& item) {
        return item.surface == surface;
    }));
    win.destroy();
}

void Phase12EffectsTest::theSharesGoOnWithoutAJump()
{
    const RectI old{0, 0, 200, 100};
    const RectI target{0, 0, 400, 200};
    LayoutCrossfadeState start;
    start.active = true;
    start.fromRect = old;
    start.toRect = RectI{0, 0, 300, 150};
    start.committedWidth = start.capturedWidth = start.contentWidth = 200;
    start.committedHeight = start.capturedHeight = start.contentHeight = 100;
    start.shownShareX = start.liveShareX = 0.5;
    start.shownShareY = start.liveShareY = 0.5;
    start.bendShares(0.0f);
    // A glide that ends before the path. The answer of the client then has the rest of the path.
    {
        LayoutCrossfadeState cf = start;
        QVERIFY(cf.applyProgress(0.1f, true));
        cf.glideTo(target);
        cf.applyGlide(0.1f, true);
        cf.advanceShare(old);
        const double before = cf.shownShareX;
        QCOMPARE(before, 0.5);
        cf.applyGlide(1.0f, false);
        QVERIFY(cf.applyProgress(0.5f, true));
        cf.advanceShare(target);
        QCOMPARE(cf.liveShareX, 1.0);
        const double after = cf.shownShareX;
        QVERIFY(cf.applyProgress(0.75f, true));
        cf.advanceShare(target);
        QVERIFY(cf.shownShareX > after && cf.shownShareX < 1.0);
    }
    // A spring swings past its end and back. A commit in between keeps its share.
    {
        LayoutCrossfadeState cf = start;
        QVERIFY(cf.applyProgress(1.05f, true));
        const RectI other{0, 0, 240, 120};
        cf.advanceShare(other);
        QCOMPARE(cf.liveShareX, 0.8);
        QVERIFY(cf.applyProgress(0.98f, true));
        cf.advanceShare(other);
        QCOMPARE(cf.liveShareX, 0.8);
    }
}

// 697 pixels that stretch to 1920 give a little more than 1920 as a number. The window ends at the edge of its output,
// and the next output does not draw it.
void Phase12EffectsTest::aPackEndsAtTheEdgeOfTheOutput()
{
    MorphScene scene;
    Compositor& comp = scene.comp;
    QVERIFY(scene.init("phosphor-p12-pack-edge", {specAt("A", {0, 0, 1920, 480}), specAt("B", {1920, 0, 640, 480})}));
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 697, 400, 0xFFCC3344u));
    const ViewId vid = comp.views().ids().front();
    const LayoutCrossfadeState* const cf = scene.morph(vid, RectI{0, 0, 697, 400}, RectI{0, 0, 1920, 480}, 60);
    QVERIFY(cf != nullptr);
    comp.setLayoutCrossfadeDrawnByPack(vid, true);
    QCOMPARE(comp.morphTexture(*cf).roundedOut(), (RectI{0, 0, 1920, 480}));
    const OutputFramePlan next = scene.plan(outputAt(comp, 1920, 0));
    QVERIFY(std::ranges::none_of(next.draws, [&](const QuadDrawItem& item) {
        return item.surface == comp.views().hot(vid)->surface;
    }));
    win.destroy();
}

// A client draws its old size again before it answers. The window goes on to its new size, and does not turn back.
void Phase12EffectsTest::aSlowClientDoesNotTurnTheMorphBack()
{
    MorphScene scene;
    Compositor& comp = scene.comp;
    QVERIFY(scene.init("phosphor-p12-slow", {makeOutputSpec(640, 480)}));
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 200, 150, 0xFFCC3344u));
    const ViewId vid = comp.views().ids().front();
    const RectI target{200, 160, 400, 300};
    QVERIFY(scene.morph(vid, RectI{20, 20, 200, 150}, target, 0) != nullptr);
    // This commit is from before the client reads the new size.
    wl_surface_attach(win.surface, win.buf.buffer, 0, 0);
    wl_surface_damage_buffer(win.surface, 0, 0, 200, 150);
    wl_surface_commit(win.surface);
    pumpWayland(scene.client.display, comp, 6);
    ViewHot* const vh = comp.views().hot(vid);
    QCOMPARE(vh->geometry.width, 200);
    std::int32_t last = 200;
    for (std::uint64_t ms = 0; ms < 200; ms += 4) {
        if (ms == 100) {
            // A layout transaction that still waits has another size. The window does not have it yet.
            vh->pendingGeometry.width = 300;
        }
        const std::uint64_t nowNs = MorphScene::kStartNs + ms * 1'000'000ULL;
        comp.setClockOverrideNs(nowNs);
        (void)comp.advanceEffects(nowNs);
        const LayoutCrossfadeState* const cf = comp.activeLayoutCrossfadeForView(vid);
        QVERIFY(cf != nullptr);
        QCOMPARE(cf->toRect.width, 400);
        QCOMPARE_GE(cf->interpolatedRect().width, last);
        last = cf->interpolatedRect().width;
    }
    // The client still did not answer at the end. The window goes back to the size that it has, in small steps.
    for (std::uint64_t ms = 200; ms < 420; ms += 4) {
        const std::uint64_t nowNs = MorphScene::kStartNs + ms * 1'000'000ULL;
        comp.setClockOverrideNs(nowNs);
        (void)comp.advanceEffects(nowNs);
        const LayoutCrossfadeState* const cf = comp.activeLayoutCrossfadeForView(vid);
        const std::int32_t width = cf ? cf->interpolatedRect().width : vh->geometry.width;
        QCOMPARE_LE(std::abs(width - last), 20);
        last = width;
    }
    QVERIFY(comp.activeLayoutCrossfadeForView(vid) == nullptr);
    QCOMPARE(last, 200);

    // A client that answers and keeps its old size does not want the new one.
    comp.setClockOverrideNs(MorphScene::kStartNs);
    EffectsConfig fx = comp.effectsConfig();
    fx.animationsEnabled = false;
    comp.setEffectsConfig(fx);
    QVERIFY(scene.morph(vid, RectI{20, 20, 200, 150}, target, 20) != nullptr);
    pumpWayland(scene.client.display, comp, 6);
    wl_surface_attach(win.surface, win.buf.buffer, 0, 0);
    wl_surface_damage_buffer(win.surface, 0, 0, 200, 150);
    wl_surface_commit(win.surface);
    pumpWayland(scene.client.display, comp, 6);
    (void)comp.advanceEffects(MorphScene::kStartNs + 20'000'000ULL);
    QCOMPARE(comp.activeLayoutCrossfadeForView(vid)->toRect.width, 200);
    win.destroy();
}

// A new output gets the bit of a removed one. A morph that left the removed output does not leave the new one.
void Phase12EffectsTest::aRemovedOutputLeavesTheMorph()
{
    MorphScene scene;
    Compositor& comp = scene.comp;
    QVERIFY(scene.init("phosphor-p12-removed", {specAt("A", {0, 0, 320, 240}), specAt("B", {320, 0, 320, 240})}));
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 100, 80, 0xFFCC3344u));
    const ViewId vid = comp.views().ids().front();
    const OutputId a = outputAt(comp, 0, 0);
    const std::uint64_t bit = std::uint64_t{1} << comp.outputs().hot(a)->bitIndex;
    const LayoutCrossfadeState* cf = scene.morph(vid, RectI{100, 20, 100, 80}, RectI{400, 20, 100, 80}, 10);
    QVERIFY(cf != nullptr);
    QCOMPARE(cf->leftOutputs, bit);
    comp.removeOutput(a);
    cf = comp.activeLayoutCrossfadeForView(vid);
    QVERIFY(cf != nullptr);
    QCOMPARE(cf->leftOutputs, std::uint64_t{0});
    win.destroy();
}

// Each step repaints the place that the window leaves and the place that it takes, in every buffer of the output.
void Phase12EffectsTest::morphStepsDamageWhereTheWindowIsShown()
{
    MorphScene scene;
    Compositor& comp = scene.comp;
    QVERIFY(scene.init("phosphor-p12-step-damage", {makeOutputSpec(640, 480)}));
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 100, 80, 0xFFCC3344u));
    const ViewId vid = comp.views().ids().front();
    const OutputId out = comp.outputs().ids().front();
    QVERIFY(scene.morph(vid, RectI{0, 0, 100, 80}, RectI{500, 380, 100, 80}, 20) != nullptr);
    comp.applyCommits();
    OutputDamageRing* const ring = comp.outputDamageRing(out);
    QVERIFY(ring != nullptr);
    ring->commitFrame(1);
    QVERIFY(!ring->hasCurrentDamage());
    const RectI before = comp.activeLayoutCrossfadeForView(vid)->interpolatedRect();
    (void)comp.advanceEffects(MorphScene::kStartNs + 60'000'000ULL);
    const RectI after = comp.activeLayoutCrossfadeForView(vid)->interpolatedRect();
    QVERIFY(!before.intersects(after));
    OutputDamageRing::DamageList damage;
    ring->acquireBufferDamage(1, damage);
    QVERIFY(damage.coversRect(before));
    QVERIFY(damage.coversRect(after));
    QVERIFY(!damage.coversRect(RectI{0, 0, 640, 480}));
    win.destroy();
}

// The crop of a scrolling workspace hides a window beside its own output. It does not hide the window on the output
// that a morph leaves.
void Phase12EffectsTest::morphLeavesTheOutputWithoutTheCropOfTheNewOne()
{
    MorphScene scene;
    Compositor& comp = scene.comp;
    QVERIFY(scene.init("phosphor-p12-left-crop", {specAt("A", {0, 0, 320, 240}), specAt("B", {320, 0, 320, 240})}));
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 100, 80, 0xFFCC3344u));
    const ViewId vid = comp.views().ids().front();
    const SurfaceId surface = comp.views().hot(vid)->surface;
    const OutputId a = outputAt(comp, 0, 0);
    const OutputId b = outputAt(comp, 320, 0);
    // The new output has a strip of 8 pixels that shows no windows.
    const RectI crop{328, 0, 312, 240};
    const auto drawsOn = [&](OutputId output) {
        const OutputFramePlan plan = scene.plan(output);
        return std::ranges::any_of(plan.draws, [&](const QuadDrawItem& item) {
            return item.surface == surface && (item.cropPixels.isEmpty() || item.cropPixels.intersects(item.dstPixels));
        });
    };
    for (const bool pack : {false, true}) {
        const LayoutCrossfadeState* const cf = scene.morph(vid, RectI{100, 20, 100, 80}, RectI{400, 20, 100, 80}, 0);
        QVERIFY(cf != nullptr);
        comp.setLayoutCrossfadeDrawnByPack(vid, pack);
        QCOMPARE(comp.views().hot(vid)->output, b);
        QVERIFY(comp.scene().setCrop(comp.views().hot(vid)->viewRootNode, crop));
        QVERIFY(drawsOn(a));
        // A second layout change on the new output does not hide the part that is still on the old one.
        (void)comp.advanceEffects(MorphScene::kStartNs + 40'000'000ULL);
        const RectI crossing = comp.activeLayoutCrossfadeForView(vid)->interpolatedRect();
        QVERIFY(crossing.x < 320 && crossing.right64() > 320);
        QVERIFY(comp.setViewGeometry(vid, RectI{500, 20, 100, 80}, false));
        comp.setLayoutCrossfadeDrawnByPack(vid, pack);
        QVERIFY(comp.scene().setCrop(comp.views().hot(vid)->viewRootNode, crop));
        QVERIFY(drawsOn(a));
        // A transaction puts the window back on the first output, and it is still shown on the second one.
        comp.setClockOverrideNs(MorphScene::kStartNs + 40'000'000ULL);
        comp.applyTransactionViewGeometry(vid, RectI{100, 20, 100, 80}, false, 0);
        QCOMPARE(comp.views().hot(vid)->output, a);
        (void)comp.advanceEffects(MorphScene::kStartNs + 40'000'000ULL);
        QVERIFY(comp.scene().setCrop(comp.views().hot(vid)->viewRootNode, RectI{0, 0, 312, 240}));
        QVERIFY(comp.activeLayoutCrossfadeForView(vid)->interpolatedRect().right64() > 320);
        QVERIFY(drawsOn(b));
        // The path ends while its end still glides back. A new morph starts there, and the window is still on both.
        comp.cancelLayoutCrossfade(vid);
        comp.setClockOverrideNs(MorphScene::kStartNs);
        QVERIFY(comp.setViewGeometry(vid, RectI{400, 20, 100, 80}, false));
        for (const std::uint64_t ms : {100, 190, 210}) {
            comp.setClockOverrideNs(MorphScene::kStartNs + ms * 1'000'000ULL);
            if (ms == 190) {
                comp.applyTransactionViewGeometry(vid, RectI{100, 20, 100, 80}, false, 0);
            }
            (void)comp.advanceEffects(MorphScene::kStartNs + ms * 1'000'000ULL);
        }
        QVERIFY(comp.activeLayoutCrossfadeForView(vid)->pathDone);
        QVERIFY(comp.activeLayoutCrossfadeForView(vid)->interpolatedRect().right64() > 320);
        QVERIFY(comp.setViewGeometry(vid, RectI{20, 20, 100, 80}, false));
        QVERIFY(!comp.activeLayoutCrossfadeForView(vid)->pathDone);
        QVERIFY(comp.scene().setCrop(comp.views().hot(vid)->viewRootNode, RectI{0, 0, 312, 240}));
        QVERIFY(drawsOn(b));
        comp.cancelLayoutCrossfade(vid);
        comp.setClockOverrideNs(MorphScene::kStartNs);
        QVERIFY(comp.setViewGeometry(vid, RectI{400, 20, 100, 80}, false));
        QVERIFY(comp.scene().setCrop(comp.views().hot(vid)->viewRootNode, crop));
        // A morph inside the workspace stays inside its crop.
        comp.cancelLayoutCrossfade(vid);
        QVERIFY(!drawsOn(a));
        QVERIFY(comp.setViewGeometry(vid, RectI{330, 20, 100, 80}, false));
        comp.cancelLayoutCrossfade(vid);
        QVERIFY(comp.scene().setCrop(comp.views().hot(vid)->viewRootNode, crop));
        QVERIFY(comp.setViewGeometry(vid, RectI{280, 20, 200, 80}, false));
        QVERIFY(comp.activeLayoutCrossfadeForView(vid) != nullptr);
        (void)comp.advanceEffects(MorphScene::kStartNs + 150'000'000ULL);
        QVERIFY(comp.activeLayoutCrossfadeForView(vid)->interpolatedRect().x < 320);
        QVERIFY(comp.scene().setCrop(comp.views().hot(vid)->viewRootNode, crop));
        QVERIFY(!drawsOn(a));
        QVERIFY(drawsOn(b));
        const OutputFramePlan plan = scene.plan(b);
        const auto draw = std::ranges::find(plan.draws, surface, &QuadDrawItem::surface);
        QVERIFY(draw != plan.draws.end());
        QCOMPARE(draw->cropPixels, (RectI{8, 0, 312, 240}));
        comp.cancelLayoutCrossfade(vid);
        QVERIFY(comp.scene().setCrop(comp.views().hot(vid)->viewRootNode, RectI{}));
        EffectsConfig fx = comp.effectsConfig();
        fx.animationsEnabled = false;
        comp.setEffectsConfig(fx);
    }
    win.destroy();
}

// The tab indicator is not in the scene. It keeps its size in the middle of its edge of the window that is shown.
void Phase12EffectsTest::theTabIndicatorMovesWithTheMorph()
{
    MorphScene scene;
    Compositor& comp = scene.comp;
    QVERIFY(scene.init("phosphor-p12-indicator", {makeOutputSpec(640, 480)}));
    comp.setDecorationMode(DecorationMode::ClientSide);
    TestToplevel first;
    TestToplevel second;
    QVERIFY(first.map(scene.client, comp, 200, 150, 0xFFCC3344u));
    QVERIFY(second.map(scene.client, comp, 200, 150, 0xFF33CC44u));
    const TabGroupId group = comp.createTabGroup(comp.views().ids()[0]);
    QVERIFY(comp.addViewToTabGroup(group, comp.views().ids()[1]));
    const ViewId vid = comp.tabGroups().hot(group)->activeView;
    const OutputHot& oh = *comp.outputs().hot(comp.outputs().ids().front());
    for (const TabIndicatorEdge edge : {TabIndicatorEdge::Left, TabIndicatorEdge::Top}) {
        TabIndicatorConfig config = comp.tabIndicatorConfig();
        config.enabled = true;
        config.edge = edge;
        comp.setTabIndicatorConfig(config);
        const LayoutCrossfadeState* const cf = scene.morph(vid, RectI{40, 40, 200, 150}, RectI{220, 160, 400, 300}, 30);
        QVERIFY(cf != nullptr);
        RectI rest;
        RectI bar;
        std::vector<RectI> segments;
        QVERIFY(comp.computeTabIndicatorLayout(group, rest, segments));
        QVERIFY(comp.tabIndicatorLayoutOn(oh, group, 0, 0, bar, segments));
        const RectI target = comp.views().hot(vid)->geometry;
        const RectI shown = cf->interpolatedRect();
        QCOMPARE(bar.width, rest.width);
        QCOMPARE(bar.height, rest.height);
        if (edge == TabIndicatorEdge::Left) {
            QCOMPARE(bar.x - shown.x, rest.x - target.x);
            QCOMPARE_LE(std::abs((2 * bar.y + bar.height) - (2 * shown.y + shown.height)), 3);
        } else {
            QCOMPARE(bar.y - shown.y, rest.y - target.y);
            QCOMPARE_LE(std::abs((2 * bar.x + bar.width) - (2 * shown.x + shown.width)), 3);
        }
        QCOMPARE(bar.united(segments.front()), bar);
        QCOMPARE(comp.shownViewBounds(vid).intersected(bar), bar);
        comp.cancelLayoutCrossfade(vid);
        EffectsConfig still = comp.effectsConfig();
        still.animationsEnabled = false;
        comp.setEffectsConfig(still);
        // A bar for a large window reaches past a small one, and the damage covers it.
        config.fraction = 1.0f;
        comp.setTabIndicatorConfig(config);
        QVERIFY(scene.morph(vid, RectI{300, 220, 60, 50}, RectI{0, 0, 600, 440}, 0) != nullptr);
        QVERIFY(comp.tabIndicatorLayoutOn(oh, group, 0, 0, bar, segments));
        QVERIFY(std::max(bar.width, bar.height) > 300);
        QCOMPARE(comp.shownViewBounds(vid).intersected(bar), bar);
        config.fraction = 0.5f;
        comp.setTabIndicatorConfig(config);
        comp.cancelLayoutCrossfade(vid);
        EffectsConfig fx = comp.effectsConfig();
        fx.animationsEnabled = false;
        comp.setEffectsConfig(fx);
    }
    first.destroy();
    second.destroy();
}

// The morph gives the place of the window, and the transform scales the window around the center of that place.
void Phase12EffectsTest::transformAppliesAfterTheMorph()
{
    MorphScene scene;
    Compositor& comp = scene.comp;
    QVERIFY(scene.init("phosphor-p12-order", {makeOutputSpec(640, 480)}));
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 400, 300, 0xFFCC3344u));
    const ViewId vid = comp.views().ids().front();
    const LayoutCrossfadeState* cf = scene.morph(vid, RectI{0, 0, 400, 300}, RectI{200, 160, 400, 300}, 0);
    QVERIFY(cf != nullptr);
    comp.startViewTransform2D(vid, 0.5f, 0.5f, 0.5f, 200);
    (void)comp.advanceEffects(MorphScene::kStartNs + 60'000'000ULL);
    cf = comp.activeLayoutCrossfadeForView(vid);
    const Transform2DState* const tr = comp.activeTransform2DForView(vid);
    QVERIFY(cf != nullptr && tr != nullptr);
    QVERIFY(tr->curScaleX > 0.5f && tr->curScaleX < 1.0f);
    const RectI shown = cf->interpolatedRect();
    const double w = shown.width * static_cast<double>(tr->curScaleX);
    const double h = shown.height * static_cast<double>(tr->curScaleY);
    const double x = shown.x + (shown.width - w) / 2;
    const double y = shown.y + (shown.height - h) / 2;
    const OutputFramePlan plan = scene.plan(comp.outputs().ids().front());
    const RectI drawn = drawnRect(plan, comp.views().hot(vid)->surface);
    QCOMPARE_LE(std::abs(drawn.x - x), 1.0);
    QCOMPARE_LE(std::abs(drawn.y - y), 1.0);
    QCOMPARE_LE(std::abs(drawn.width - w), 1.0);
    QCOMPARE_LE(std::abs(drawn.height - h), 1.0);
    // The snapshot has the size of the window and no shadows, so it is at the same place. The damage of the step covers
    // both.
    RectI snapshot;
    for (const QuadDrawItem& item : plan.draws) {
        if (item.op == DrawOpKind::ExternalTexture) {
            snapshot = snapshot.united(item.dstPixels);
        }
    }
    QCOMPARE(snapshot, drawn);
    QCOMPARE(comp.shownViewBounds(vid).intersected(drawn), drawn);
    win.destroy();
}

// A composite is upright and has its alpha, whatever the buffer of the client is. A copy has the form of the buffer at
// the time of the capture.
void Phase12EffectsTest::morphDrawsTheSnapshotAsItWasCaptured()
{
    MorphScene scene;
    Compositor& comp = scene.comp;
    QVERIFY(scene.init("phosphor-p12-form", {makeOutputSpec(640, 480)}));
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 200, 150, 0xFFCC3344u, false, WL_SHM_FORMAT_XRGB8888));
    const ViewId vid = comp.views().ids().front();
    for (const bool composite : {true, false}) {
        scene.capture = SnapshotCaptureResult{};
        scene.capture.textureId = 78;
        scene.capture.isComposite = composite;
        scene.capture.bufferTransform = composite ? 0 : WL_OUTPUT_TRANSFORM_90;
        scene.capture.formatFlags = composite ? QuadFormatFlags::None : QuadFormatFlags::YInvert;
        scene.capture.frameRect = RectI{20, 20, 200, 150};
        scene.capture.canvasRect = scene.capture.frameRect;
        QVERIFY(scene.morph(vid, RectI{20, 20, 200, 150}, RectI{200, 160, 400, 300}) != nullptr);
        const OutputFramePlan plan = scene.plan(comp.outputs().ids().front());
        const auto snapshot = std::ranges::find(plan.draws, DrawOpKind::ExternalTexture, &QuadDrawItem::op);
        QVERIFY(snapshot != plan.draws.end());
        QCOMPARE(snapshot->bufferTransform, scene.capture.bufferTransform);
        QVERIFY(snapshot->formatFlags == scene.capture.formatFlags);
        comp.cancelLayoutCrossfade(vid);
        EffectsConfig fx = comp.effectsConfig();
        fx.animationsEnabled = false;
        comp.setEffectsConfig(fx);
    }
    win.destroy();
}

// The blur region of the client is behind the window where the morph and the transform show it.
void Phase12EffectsTest::morphBlursBehindTheShownWindow()
{
#ifndef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
    QSKIP("Built without ext-background-effect-v1");
#else
    MorphScene scene;
    Compositor& comp = scene.comp;
    QVERIFY(scene.init("phosphor-p12-morph-blur", {makeOutputSpec(640, 480)}));
    EffectsConfig fx = comp.effectsConfig();
    fx.blurEnabled = true;
    fx.blurRadiusPx = 12;
    fx.blurStrength = 1.0f;
    comp.setEffectsConfig(fx);
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 400, 300, 0x30080808u));
    const ViewId vid = comp.views().ids().front();
    ext_background_effect_surface_v1* const bg =
        ext_background_effect_manager_v1_get_background_effect(scene.client.bgEffectMgr, win.surface);
    wl_region* const band = wl_compositor_create_region(scene.client.compositor);
    wl_region_add(band, 0, 0, 400, 100);
    ext_background_effect_surface_v1_set_blur_region(bg, band);
    wl_region_destroy(band);
    wl_surface_commit(win.surface);
    pumpWayland(scene.client.display, comp, 6);
    // The client still draws its old size, and all of its content stretches to the shown frame.
    const RectI content{200, 160, 400, 300};
    const RectI target{200, 160, 200, 150};
    const LayoutCrossfadeState* const cf = scene.morph(vid, RectI{20, 20, 400, 300}, target);
    QVERIFY(cf != nullptr);
    const RectI shown = cf->interpolatedRect();
    {
        const OutputFramePlan plan = scene.plan(comp.outputs().ids().front());
        QCOMPARE(plan.blurClipRectsPx.size(), std::size_t{1});
        QCOMPARE(plan.blurClipRectsPx[0], stretchedIn(RectI{200, 160, 400, 100}, content, shown));
    }
    comp.startViewTransform2D(vid, 0.5f, 0.5f, 0.5f, 200);
    {
        const Transform2DState* const tr = comp.activeTransform2DForView(vid);
        QVERIFY(tr != nullptr && tr->movesOrScales());
        const OutputFramePlan plan = scene.plan(comp.outputs().ids().front());
        const RectI window = drawnRect(plan, comp.views().hot(vid)->surface);
        QVERIFY(window.width < shown.width);
        QCOMPARE(plan.blurClipRectsPx.size(), std::size_t{1});
        QCOMPARE(plan.blurClipRectsPx[0].x, window.x);
        QCOMPARE(plan.blurClipRectsPx[0].y, window.y);
        QCOMPARE(plan.blurClipRectsPx[0].width, window.width);
        QCOMPARE_LE(std::abs(plan.blurClipRectsPx[0].height - window.height / 3), 1);
    }
    {
        // A crop with round corners has them at the part of the content that is shown, and not at the frame at rest.
        const ViewHot* const vh = comp.views().hot(vid);
        comp.applyTransactionViewGeometry(vid, target, /*cropLateClient=*/true, 1);
        comp.scene().setCornerRadii(comp.surfaces().hot(vh->surface)->contentNode, {8, 8, 8, 8}, 0);
        (void)comp.advanceEffects(MorphScene::kStartNs + 60'000'000ULL);
        QCOMPARE(comp.scene().hot(vh->blurNode)->cutoutLocalGeometry.width,
                 static_cast<std::int32_t>(std::lround(400.0 / cf->liveShareX)));
    }
    ext_background_effect_surface_v1_destroy(bg);
    win.destroy();
#endif
}

// The client sees one move from the old output to the new one, not a visit to each output that the morph crosses.
void Phase12EffectsTest::morphDoesNotChangeTheOutputsOfTheSurface()
{
    MorphScene scene;
    Compositor& comp = scene.comp;
    QVERIFY(scene.init("phosphor-p12-member", {specAt("A", {0, 0, 320, 240}), specAt("B", {320, 0, 320, 240})}));
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 100, 80, 0xFFCC3344u));
    const ViewId vid = comp.views().ids().front();
    const OutputId b = outputAt(comp, 320, 0);
    for (const bool pack : {false, true}) {
        const LayoutCrossfadeState* const cf = scene.morph(vid, RectI{20, 20, 100, 80}, RectI{400, 20, 100, 80}, 0);
        QVERIFY(cf != nullptr);
        comp.setLayoutCrossfadeDrawnByPack(vid, pack);
        QVERIFY(cf->interpolatedRect().right64() < 320);
        updateGlobalSurfaceVisibility(comp);
        const SurfaceHot* const sh = comp.surfaces().hot(comp.views().hot(vid)->surface);
        QCOMPARE(sh->committed.primaryOutput, b);
        QCOMPARE(sh->committed.activeOutputsMask, std::uint64_t{1} << comp.outputs().hot(b)->bitIndex);
        comp.cancelLayoutCrossfade(vid);
        EffectsConfig fx = comp.effectsConfig();
        fx.animationsEnabled = false;
        comp.setEffectsConfig(fx);
    }
    win.destroy();
}

// Without a pack, the window is drawn on the output that it leaves for as long as it is there.
void Phase12EffectsTest::morphDrawsOnEachOutputThatItReaches()
{
    MorphScene scene;
    Compositor& comp = scene.comp;
    QVERIFY(scene.init("phosphor-p12-two", {specAt("A", {0, 0, 320, 240}), specAt("B", {320, 0, 320, 240})}));
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 100, 80, 0xFFCC3344u));
    const ViewId vid = comp.views().ids().front();
    const SurfaceId surface = comp.views().hot(vid)->surface;
    const OutputId a = outputAt(comp, 0, 0);
    const OutputId b = outputAt(comp, 320, 0);
    const LayoutCrossfadeState* const cf = scene.morph(vid, RectI{200, 20, 100, 80}, RectI{400, 20, 100, 80}, 20);
    QVERIFY(cf != nullptr);
    const RectI shown = cf->interpolatedRect();
    QVERIFY(shown.x < 320 && shown.right64() > 320);
    QCOMPARE(drawnRect(scene.plan(a), surface), shown);
    QCOMPARE(drawnRect(scene.plan(b), surface), (RectI{shown.x - 320, shown.y, shown.width, shown.height}));
    (void)comp.advanceEffects(MorphScene::kStartNs + 150'000'000ULL);
    QVERIFY(comp.activeLayoutCrossfadeForView(vid)->interpolatedRect().x >= 320);
    QVERIFY(drawnRect(scene.plan(a), surface).isEmpty());
    QVERIFY(!drawnRect(scene.plan(b), surface).isEmpty());
    win.destroy();
}

// A pack draws on the outputs of the old and the new rect. An output that only their common bounds reach gets nothing,
// and a wobbly mesh does not take the pack away.
void Phase12EffectsTest::packDrawsOnlyWhereItsRectsReach()
{
    MorphScene scene;
    Compositor& comp = scene.comp;
    QVERIFY(scene.init(
        "phosphor-p12-l-shape",
        {specAt("A", {0, 0, 320, 240}), specAt("B", {320, 240, 320, 240}), specAt("C", {320, 0, 320, 240})}));
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 100, 80, 0xFFCC3344u));
    const ViewId vid = comp.views().ids().front();
    const SurfaceId surface = comp.views().hot(vid)->surface;
    QVERIFY(scene.morph(vid, RectI{20, 20, 100, 80}, RectI{420, 300, 100, 80}, 199) != nullptr);
    comp.setLayoutCrossfadeDrawnByPack(vid, true);
    const auto drawsWindow = [&](const OutputId output) {
        const OutputFramePlan plan = scene.plan(output);
        return std::ranges::any_of(plan.draws, [&](const QuadDrawItem& item) {
            return item.surface == surface;
        });
    };
    const OutputId left = outputAt(comp, 0, 0);
    const OutputId entered = outputAt(comp, 320, 240);
    const OutputId between = outputAt(comp, 320, 0);
    QVERIFY(left.isValid() && entered.isValid() && between.isValid());
    QVERIFY(drawsWindow(left));
    QVERIFY(drawsWindow(entered));
    QVERIFY(!drawsWindow(between));

    EffectsConfig fx = comp.effectsConfig();
    fx.wobblyEnabled = true;
    comp.setEffectsConfig(fx);
    // The mesh of a move still swings when the layout changes.
    comp.cancelLayoutCrossfade(vid);
    comp.injectPointerMotionAbsolute(10, 430.0, 310.0);
    QVERIFY(comp.beginInteractiveMove(vid, BTN_LEFT));
    comp.injectPointerMotionAbsolute(26, 470.0, 340.0);
    comp.endInteractiveGrab(false);
    QVERIFY(comp.setViewGeometry(vid, RectI{20, 20, 100, 80}, false));
    comp.cancelLayoutCrossfade(vid);
    QVERIFY(comp.setViewGeometry(vid, RectI{420, 300, 100, 80}, false));
    comp.setLayoutCrossfadeDrawnByPack(vid, true);
    QVERIFY(comp.activeWobblyForView(vid) != nullptr);
    QVERIFY(comp.activeLayoutCrossfadeForView(vid) != nullptr);
    QVERIFY(drawsWindow(left));
    win.destroy();
}

// A surface has its own plane only when nothing is above it. A window that morphs is where it is shown.
void Phase12EffectsTest::aMorphOverAPlaneCandidateBlocksThePlane()
{
    MorphScene scene;
    Compositor& comp = scene.comp;
    QVERIFY(scene.init("phosphor-p12-plane", {makeOutputSpec(640, 480)}));
    comp.setDecorationMode(DecorationMode::ClientSide);
    TestToplevel video;
    QVERIFY(video.map(scene.client, comp, 100, 80, 0xFF000000u, false, WL_SHM_FORMAT_XRGB8888));
    const ViewId videoView = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(videoView, RectI{20, 20, 100, 80}, false));
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 100, 80, 0xFFCC3344u));
    const ViewId vid = comp.views().ids().back();
    QVERIFY(vid != videoView);
    // The plan only reads the state of the buffer, so the picture does not have to be a real dma-buf.
    SurfaceHot* const sh = comp.surfaces().hot(comp.views().hot(videoView)->surface);
    sh->committed.isShm = false;
    sh->committed.isDmabuf = true;
    sh->committed.drmFormat = 0x34325258; // DRM_FORMAT_XRGB8888
    const OutputId out = comp.outputs().ids().front();
    const auto planeOf = [&] {
        OutputDamageRing::DamageList full;
        full.add(RectI{0, 0, 640, 480});
        auto list = comp.frameArena().makeVector<DrawListEntry>(64);
        comp.scene().flatten(comp.scene().root(), RectI{0, 0, 640, 480}, list, RectI{},
                             FlattenCull::KeepDrawnElsewhere);
        auto info = comp.frameArena().makeVector<DrawVisibilityInfo>(64);
        OutputVisibilityResult result;
        computeOutputVisibility(comp, out, list, full, info, result);
        return queryOverlayPlane(comp, out, list, info, false, false, DebugRenderMode::None);
    };
    QVERIFY(comp.setViewGeometry(vid, RectI{400, 300, 100, 80}, false));
    QVERIFY(planeOf().eligible);
    // The window ends beside the video, and it is still above it.
    QVERIFY(scene.morph(vid, RectI{60, 40, 100, 80}, RectI{400, 300, 100, 80}, 0) != nullptr);
    QVERIFY(!planeOf().eligible);
    (void)comp.advanceEffects(MorphScene::kStartNs + 150'000'000ULL);
    QVERIFY(comp.activeLayoutCrossfadeForView(vid) != nullptr);
    QVERIFY(planeOf().eligible);
    // The other way: the window ends above the video, and it is not there yet.
    comp.cancelLayoutCrossfade(vid);
    EffectsConfig fx = comp.effectsConfig();
    fx.animationsEnabled = false;
    comp.setEffectsConfig(fx);
    QVERIFY(scene.morph(vid, RectI{400, 300, 100, 80}, RectI{60, 40, 100, 80}, 0) != nullptr);
    QVERIFY(planeOf().eligible);
    sh->committed.isDmabuf = false;
    sh->committed.isShm = true;
    win.destroy();
    video.destroy();
}

void Phase12EffectsTest::aCancelledMorphLeavesTheSceneAsItWas()
{
    MorphScene scene;
    Compositor& comp = scene.comp;
    QVERIFY(scene.init("phosphor-p12-cancel", {makeOutputSpec(640, 480)}));
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 100, 80, 0xFFCC3344u));
    const ViewId vid = comp.views().ids().front();
    const SurfaceId surface = comp.views().hot(vid)->surface;
    const RectI target{400, 300, 100, 80};
    const RectI elsewhere{0, 0, 200, 200}; // The target is not in it.
    const auto holdsWindow = [&](FlattenCull cull) {
        auto list = comp.frameArena().makeVector<DrawListEntry>(64);
        comp.scene().flatten(comp.scene().root(), elsewhere, list, RectI{}, cull);
        return std::ranges::contains(list, surface, &DrawListEntry::surface);
    };
    QVERIFY(scene.morph(vid, RectI{20, 20, 100, 80}, target) != nullptr);
    QVERIFY(holdsWindow(FlattenCull::KeepDrawnElsewhere));
    QVERIFY(!holdsWindow(FlattenCull::ByGeometry));
    comp.cancelLayoutCrossfade(vid);
    QVERIFY(!holdsWindow(FlattenCull::KeepDrawnElsewhere));
    QCOMPARE(drawnRect(scene.plan(comp.outputs().ids().front()), surface), target);
    // The end of a morph clears it too.
    EffectsConfig fx = comp.effectsConfig();
    fx.animationsEnabled = false;
    comp.setEffectsConfig(fx);
    QVERIFY(scene.morph(vid, RectI{20, 20, 100, 80}, target) != nullptr);
    (void)comp.advanceEffects(MorphScene::kStartNs + 250'000'000ULL);
    QVERIFY(comp.activeLayoutCrossfadeForView(vid) == nullptr);
    QVERIFY(!holdsWindow(FlattenCull::KeepDrawnElsewhere));
    QCOMPARE(drawnRect(scene.plan(comp.outputs().ids().front()), surface), target);
    win.destroy();
}

void Phase12EffectsTest::theTwoPicturesOfAMorphFollowEachOther()
{
    MorphScene scene;
    Compositor& comp = scene.comp;
    QVERIFY(scene.init("phosphor-p12-order", {makeOutputSpec(640, 480)}));
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 160, 120, 0xFFCC3344u, /*requestSsd=*/true));
    const ViewId vid = comp.views().ids().front();
    TestPopup popup;
    QVERIFY(popup.show(scene.client, comp, win, RectI{100, 60, 40, 40}, 0xFF20E020u));
    const ViewHot* const vh = comp.views().hot(vid);
    const NodeId container = comp.surfaces().hot(vh->surface)->containerNode;
    QVERIFY(scene.morph(vid, RectI{40, 60, 160, 120}, RectI{200, 160, 300, 200}) != nullptr);
    const SurfaceId menu = scene.surfaceOf(popup.menu.surface);
    // An update of the decorations can put the content above the snapshot again.
    for (const bool contentOnTop : {false, true}) {
        if (contentOnTop) {
            comp.scene().raiseToTop(container);
        } else {
            comp.scene().raiseToTop(vh->snapshotNode);
        }
        const OutputFramePlan plan = scene.plan(comp.outputs().ids().front());
        std::vector<CrossfadePart> parts;
        std::size_t lastPart = 0;
        std::size_t menuAt = 0;
        for (std::size_t i = 0; i < plan.draws.size(); ++i) {
            const QuadDrawItem& draw = plan.draws[i];
            if (draw.surface == menu) {
                menuAt = i;
                QVERIFY(draw.crossfadePart == CrossfadePart::None);
            }
            if (draw.crossfadePart == CrossfadePart::None) {
                continue;
            }
            QVERIFY(draw.crossfadeView == vid);
            QVERIFY(parts.empty() || i == lastPart + 1);
            lastPart = i;
            if (parts.empty() || parts.back() != draw.crossfadePart) {
                parts.push_back(draw.crossfadePart);
            }
        }
        QVERIFY(parts == (std::vector{CrossfadePart::New, CrossfadePart::Old}));
        QVERIFY(menuAt > lastPart);
    }
    popup.destroy();
    win.destroy();
}

void Phase12EffectsTest::aMorphOfAWobblingWindowIsSolid_data()
{
    QTest::addColumn<bool>("subsurfaceReachesOut"); // The snapshot is larger than the main surface then.
    QTest::addColumn<bool>("hdr");
    QTest::addColumn<bool>("colorDescription"); // The mesh shader does not convert colors.
    QTest::newRow("one surface") << false << false << false;
    QTest::newRow("with a subsurface that reaches out") << true << false << false;
    QTest::newRow("hdr") << false << true << false;
    QTest::newRow("color description") << false << false << true;
    QTest::newRow("hdr, with a subsurface that reaches out") << true << true << false;
}

/// A window that the user dropped still wobbles when its tile moves it.
void Phase12EffectsTest::aMorphOfAWobblingWindowIsSolid()
{
    QFETCH(bool, subsurfaceReachesOut);
    QFETCH(bool, hdr);
    QFETCH(bool, colorDescription);
    MorphPixels scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
    }
    QVERIFY(scene.init());
    Compositor& comp = scene.comp;
    if (hdr) {
        QVERIFY(comp.setOutputHdr(scene.out, true));
    }
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 240, 200, 0xFFCC3344u));
    ColorSurface sub;
    wl_subsurface* subsurface = nullptr;
    if (subsurfaceReachesOut) {
        QVERIFY(sub.create(scene.client));
        subsurface = wl_subcompositor_get_subsurface(scene.client.subcompositor, sub.surface, win.surface);
        wl_subsurface_set_position(subsurface, -60, -40);
        QVERIFY(sub.show(scene.client, 80, 60, 0xFFCC3344u));
        scene.recolor(win, 0xFFCC3344u);
    }
    if (colorDescription) {
        for (const SurfaceId id : comp.surfaces().ids()) {
            comp.surfaces().hot(id)->committed.hasColorDescription = true;
            comp.surfaces().hot(id)->committed.colorDescription =
                makeHdrPqImageDescription(1000.0f, 400.0f, 0.005f, 203.0f);
        }
    }
    const ViewId vid = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(vid, RectI{80, 80, 240, 200}, false));
    QVERIFY(scene.frame(0, true));
    const auto shownAt = [&](int x, int y) {
        const QRgb pixel = scene.picture().pixel(x, y);
        return Premultiplied{double(qRed(pixel)), double(qGreen(pixel)), double(qBlue(pixel)), 255.0};
    };
    const Premultiplied window = shownAt(200, 180);
    const Premultiplied background = shownAt(600, 440);
    scene.animate();
    EffectsConfig fx = comp.effectsConfig();
    fx.wobblyEnabled = true;
    comp.setEffectsConfig(fx);
    comp.injectPointerMotionAbsolute(10, 120.0, 100.0);
    QVERIFY(comp.beginInteractiveMove(vid, BTN_LEFT));
    comp.injectPointerMotionAbsolute(20, 150.0, 120.0);
    QVERIFY(scene.frame(16));
    comp.endInteractiveGrab(false);
    const RectI dropped = comp.views().hot(vid)->geometry;
    QVERIFY(comp.setViewGeometry(vid, RectI{dropped.x + 120, dropped.y + 60, 250, 210}, false));
    int morphSteps = 0;
    int laterSteps = 0;
    for (const std::uint64_t ms : {48, 80, 112, 144, 240, 260, 280}) {
        QVERIFY(scene.frame(ms));
        const bool inMorph = comp.activeLayoutCrossfadeForView(vid) != nullptr;
        const WobblyMesh* const mesh = comp.activeWobblyForView(vid);
        if (!mesh) {
            break;
        }
        ++(inMorph ? morphSteps : laterSteps);
        const QImage image = scene.picture();
        QVERIFY(scene.fullRepaintIsTheSame(ms));
        for (float v = 0.02f; v < 1.0f; v += 0.04f) {
            for (float u = 0.02f; u < 1.0f; u += 0.04f) {
                float x = 0.0f;
                float y = 0.0f;
                mesh->evaluateBicubic(u, v, x, y);
                const QRgb pixel = image.pixel(static_cast<int>(x), static_cast<int>(y));
                QVERIFY2(difference(pixel, window) <= 1.0, described(pixel, window).constData());
            }
        }
        QCOMPARE(countSeeThrough(image, window, background), 0);
        for (const float v : {0.4f, 0.7f, 0.95f}) {
            for (const float u : {0.4f, 0.7f, 0.95f}) {
                float x = 0.0f;
                float y = 0.0f;
                mesh->evaluateBicubic(u, v, x, y);
                double localX = 0.0;
                double localY = 0.0;
                QVERIFY(comp.surfaceAt(x, y, localX, localY) == comp.views().hot(vid)->surface);
                const CommittedSurfaceHot& committed = comp.surfaces().hot(comp.views().hot(vid)->surface)->committed;
                QVERIFY2(std::abs(localX - u * committed.surfaceWidth) < 1.0
                             && std::abs(localY - v * committed.surfaceHeight) < 1.0,
                         qPrintable(QStringLiteral("%1 %2 at %3 %4 of %5x%6")
                                        .arg(localX)
                                        .arg(localY)
                                        .arg(u)
                                        .arg(v)
                                        .arg(committed.surfaceWidth)
                                        .arg(committed.surfaceHeight)));
            }
        }
        if (!inMorph) {
            // The wobble rests where the window is, and its end moves nothing.
            const SurfaceHot* const surface = comp.surfaces().hot(comp.views().hot(vid)->surface);
            QCOMPARE(mesh->targetGeometry, comp.scene().globalGeometry(surface->contentNode));
            continue;
        }
        OutputDamageRing::DamageList full;
        full.add(RectI{0, 0, 640, 480});
        auto list = comp.frameArena().makeVector<DrawListEntry>(64);
        comp.scene().flatten(comp.scene().root(), RectI{0, 0, 640, 480}, list, RectI{},
                             FlattenCull::KeepDrawnElsewhere);
        auto info = comp.frameArena().makeVector<DrawVisibilityInfo>(64);
        OutputVisibilityResult result;
        computeOutputVisibility(comp, scene.out, list, full, info, result);
        const RectI warped = mesh->boundingBox().intersected(RectI{0, 0, 640, 480});
        int pictures = 0;
        for (std::size_t entry = 0; entry < list.size(); ++entry) {
            const bool isOld = list[entry].kind == NodeKind::Snapshot;
            if (isOld || list[entry].surface == comp.views().hot(vid)->surface) {
                // The old picture has the subsurface in it.
                QCOMPARE(info[entry].shownRect.intersected(warped), warped);
                QCOMPARE(info[entry].shownRect == warped, !(isOld && subsurfaceReachesOut));
                ++pictures;
            }
        }
        QCOMPARE(pictures, 2);
    }
    QVERIFY(morphSteps > 0);
    QVERIFY(laterSteps > 0);
    if (subsurface) {
        wl_subsurface_destroy(subsurface);
        wl_surface_destroy(sub.surface);
        sub.buffer.destroy();
    }
    win.destroy();
}

void Phase12EffectsTest::aWobbleGoesWithTheWindow()
{
    WobblyMesh mesh;
    mesh.init(ViewId{}, RectI{100, 50, 300, 200}, 0.15f, 0.8f);
    mesh.active = true;
    mesh.posX[5] += 9.0f;
    mesh.posY[15] -= 7.0f;
    mesh.rebase(RectI{400, 20, 600, 100});
    for (std::size_t point = 0; point < WobblyMesh::VertexCount; ++point) {
        QVERIFY(std::abs(mesh.posX[point] - mesh.restX[point] - (point == 5 ? 9.0f : 0.0f)) < 0.01f);
        QVERIFY(std::abs(mesh.posY[point] - mesh.restY[point] + (point == 15 ? 7.0f : 0.0f)) < 0.01f);
    }
    QCOMPARE(mesh.restX[3], 1000.0f);
    // A drag that leaves the surface goes on from its edge.
    for (const bool mayBeOutside : {false, true}) {
        double x = 0.0;
        double y = 0.0;
        QCOMPARE(mesh.inverseEvaluate(380.0, 70.0, x, y, mayBeOutside), mayBeOutside);
        if (mayBeOutside) {
            QVERIFY(std::abs(x - 380.0) < 1.5 && std::abs(y - 70.0) < 1.5);
        }
        float shownX = 0.0f;
        float shownY = 0.0f;
        mesh.evaluateBicubic(0.3f, 0.6f, shownX, shownY);
        QVERIFY(mesh.inverseEvaluate(shownX, shownY, x, y, mayBeOutside));
        QVERIFY(std::abs(x - 580.0) < 0.1 && std::abs(y - 80.0) < 0.1);
    }
}

/// The client is late with a smaller size, and the crop shows only the frame of its surface.
void Phase12EffectsTest::aCroppedWindowWobblesInItsFrame()
{
    MorphPixels scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
    }
    QVERIFY(scene.init());
    Compositor& comp = scene.comp;
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 300, 200, 0xFFCC3344u));
    const ViewId vid = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(vid, RectI{40, 40, 200, 200}, false));
    comp.cropViewUntilLayoutCompletes(vid);
    QVERIFY(comp.views().hot(vid)->croppedLateClient);
    QVERIFY(scene.frame(0, true));
    const auto windowWidth = [&](int y) {
        const QImage image = scene.picture();
        int width = 0;
        for (int x = 0; x < image.width(); ++x) {
            width += qRed(image.pixel(x, y)) > 150 ? 1 : 0;
        }
        return width;
    };
    QCOMPARE(windowWidth(140), 200);
    scene.animate();
    EffectsConfig fx = comp.effectsConfig();
    fx.wobblyEnabled = true;
    comp.setEffectsConfig(fx);
    comp.injectPointerMotionAbsolute(10, 60.0, 60.0);
    QVERIFY(comp.beginInteractiveMove(vid, BTN_LEFT));
    QVERIFY(scene.frame(8));
    QVERIFY(comp.views().hot(vid)->croppedLateClient);
    QVERIFY(comp.activeWobblyForView(vid) != nullptr);
    QVERIFY2(std::abs(windowWidth(140) - 200) <= 1, qPrintable(QString::number(windowWidth(140))));
    comp.injectPointerMotionAbsolute(20, 260.0, 60.0);
    QVERIFY(scene.frame(16));
    const WobblyMesh* const mesh = comp.activeWobblyForView(vid);
    QVERIFY(mesh != nullptr);
    // The content of the surface from 0 to 200 of its 300 pixels is shown, wherever the mesh is.
    for (const float u : {0.05f, 0.3f, 0.6f, 0.75f, 0.95f}) {
        float x = 0.0f;
        float y = 0.0f;
        mesh->evaluateBicubic(u, 0.5f, x, y);
        double localX = 0.0;
        double localY = 0.0;
        const SurfaceId hit = comp.surfaceAt(x, y, localX, localY);
        QCOMPARE(hit.isValid(), u < 0.66f);
        QCOMPARE(qRed(scene.picture().pixel(static_cast<int>(x), static_cast<int>(y))) > 150, u < 0.66f);
        if (hit.isValid()) {
            QVERIFY(std::abs(localX - u * 300.0) < 1.0);
        }
    }
    // A morph shows more of the content than the frame at rest does, and the input goes with the picture.
    comp.endInteractiveGrab(false);
    const RectI dropped = comp.views().hot(vid)->geometry;
    QVERIFY(comp.setViewGeometry(vid, RectI{dropped.x, dropped.y, 100, 200}, false));
    comp.cropViewUntilLayoutCompletes(vid);
    QVERIFY(scene.frame(24));
    QVERIFY(comp.views().hot(vid)->croppedLateClient);
    QVERIFY(comp.activeLayoutCrossfadeForView(vid) != nullptr);
    const WobblyMesh* const morphing = comp.activeWobblyForView(vid);
    QVERIFY(morphing != nullptr);
    const QImage image = scene.picture();
    int beyondTheFrame = 0;
    for (float u = 0.05f; u < 1.0f; u += 0.05f) {
        float x = 0.0f;
        float y = 0.0f;
        morphing->evaluateBicubic(u, 0.5f, x, y);
        const auto isWindow = [&](int at) {
            return qRed(image.pixel(at, static_cast<int>(y))) > 150;
        };
        if (isWindow(static_cast<int>(x) - 3) != isWindow(static_cast<int>(x) + 3)) {
            continue; // The edge
        }
        double localX = 0.0;
        double localY = 0.0;
        QCOMPARE(comp.surfaceAt(x, y, localX, localY).isValid(), isWindow(static_cast<int>(x)));
        beyondTheFrame += isWindow(static_cast<int>(x)) && u * 300.0f > 101.0f ? 1 : 0;
    }
    QVERIFY(beyondTheFrame > 0);
    win.destroy();
}

void Phase12EffectsTest::aWobbleKeepsItsLayerAtAFractionalScale()
{
    MorphPixels scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
    }
    QVERIFY(scene.init(1.25));
    Compositor& comp = scene.comp;
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 121, 101, 0xFFCC3344u));
    ColorSurface sub;
    QVERIFY(sub.create(scene.client));
    wl_subsurface* const subsurface =
        wl_subcompositor_get_subsurface(scene.client.subcompositor, sub.surface, win.surface);
    wl_subsurface_set_position(subsurface, 20, 20);
    QVERIFY(sub.show(scene.client, 40, 30, 0xFF20E020u));
    scene.recolor(win, 0xFFCC3344u);
    const ViewId vid = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(vid, RectI{20, 20, 121, 101}, false));
    QVERIFY(scene.frame(0, true));
    scene.animate();
    EffectsConfig fx = comp.effectsConfig();
    fx.wobblyEnabled = true;
    comp.setEffectsConfig(fx);
    comp.injectPointerMotionAbsolute(10, 40.0, 40.0);
    QVERIFY(comp.beginInteractiveMove(vid, BTN_LEFT));
    std::uint64_t allocations = 0;
    for (int step = 0; step < 32; ++step) {
        comp.injectPointerMotionAbsolute(20 + static_cast<std::uint32_t>(step), 41.0 + step, 41.0 + step / 3);
        QVERIFY(scene.frame(8 + static_cast<std::uint64_t>(step) * 8));
        // The first steps make a layer for each of the sizes.
        if (step == 15) {
            allocations = scene.renderer.renderTargetPool().allocationCount();
        }
    }
    QCOMPARE(scene.renderer.renderTargetPool().allocationCount(), allocations);
    wl_subsurface_destroy(subsurface);
    wl_surface_destroy(sub.surface);
    sub.buffer.destroy();
    win.destroy();
}

void Phase12EffectsTest::theOutputsOfASurfaceDoNotFollowTheWobble()
{
    MorphPixels scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
    }
    QVERIFY(scene.init());
    Compositor& comp = scene.comp;
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 120, 100, 0xFFCC3344u));
    const ViewId vid = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(vid, RectI{20, 20, 120, 100}, false));
    scene.animate();
    EffectsConfig fx = comp.effectsConfig();
    fx.wobblyEnabled = true;
    comp.setEffectsConfig(fx);
    comp.injectPointerMotionAbsolute(10, 30.0, 30.0);
    QVERIFY(comp.beginInteractiveMove(vid, BTN_LEFT));
    comp.injectPointerMotionAbsolute(20, 330.0, 130.0);
    QVERIFY(scene.frame(8));
    const RectI output{0, 0, 640, 480};
    OutputDamageRing::DamageList full;
    full.add(output);
    auto list = comp.frameArena().makeVector<DrawListEntry>(64);
    comp.scene().flatten(comp.scene().root(), output, list, RectI{}, FlattenCull::KeepDrawnElsewhere);
    int surfaces = 0;
    for (const VisibilityBasis basis : {VisibilityBasis::Shown, VisibilityBasis::Settled}) {
        auto info = comp.frameArena().makeVector<DrawVisibilityInfo>(64);
        OutputVisibilityResult result;
        computeOutputVisibility(comp, scene.out, list, full, info, result, basis);
        for (std::size_t entry = 0; entry < list.size(); ++entry) {
            if (list[entry].surface == comp.views().hot(vid)->surface) {
                QCOMPARE(info[entry].shownRect == comp.views().hot(vid)->geometry, basis == VisibilityBasis::Settled);
                ++surfaces;
            }
        }
    }
    QCOMPARE(surfaces, 2);
    win.destroy();
}

/// A decoration shader draws the main surface flat, so the subsurfaces and the input are flat too.
void Phase12EffectsTest::aWindowThatAShaderDrawsIsNotOnItsMesh()
{
    // The same scene runs with partial and with full repaints, for the damage of each change.
    std::vector<QImage> partial;
    std::vector<QImage> full;
    for (const bool repaintsAll : {false, true}) {
        std::vector<QImage>& pictures = repaintsAll ? full : partial;
        MorphPixels scene;
        scene.repaintsAll = repaintsAll;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init());
        Compositor& comp = scene.comp;
        TestToplevel win;
        win.windowGeometry = RectI{0, 0, 120, 100};
        QVERIFY(win.map(scene.client, comp, 120, 100, 0xFFCC3344u));
        ColorSurface sub;
        QVERIFY(sub.create(scene.client));
        wl_subsurface* const subsurface =
            wl_subcompositor_get_subsurface(scene.client.subcompositor, sub.surface, win.surface);
        wl_subsurface_set_position(subsurface, 100, 20); // It reaches out of the main surface.
        QVERIFY(sub.show(scene.client, 80, 40, 0xFF20E020u));
        scene.recolor(win, 0xFFCC3344u);
        const ViewId vid = comp.views().ids().front();
        QVERIFY(comp.setViewGeometry(vid, RectI{20, 20, 120, 100}, false));
        QVERIFY(scene.frame(0, true));
        // The shader takes the draw of the main surface out of the plan.
        struct Shader
        {
            SurfaceId surface;
            bool draws = false;
        } shader{comp.views().hot(vid)->surface};
        const std::uint64_t stage = scene.renderer.addPassStage(
            PassStageKind::SurfaceDecoration,
            [](void* data, const Compositor&, FramePlan&, OutputFramePlan& plan) {
                const Shader& self = *static_cast<const Shader*>(data);
                if (self.draws) {
                    std::erase_if(plan.draws, [&](const QuadDrawItem& draw) {
                        return draw.surface == self.surface;
                    });
                }
            },
            &shader);
        scene.animate();
        EffectsConfig fx = comp.effectsConfig();
        fx.wobblyEnabled = true;
        comp.setEffectsConfig(fx);
        comp.injectPointerMotionAbsolute(10, 25.0, 25.0);
        QVERIFY(comp.beginInteractiveMove(vid, BTN_LEFT));
        comp.injectPointerMotionAbsolute(20, 365.0, 225.0);
        const RectI geometry = comp.views().hot(vid)->geometry;
        std::uint64_t ms = 8;
        // The first frame after each change is right already.
        for (const bool draws : {false, true, false}) {
            shader.draws = draws;
            for (std::size_t step = 0; step < HeadlessSwapchain::BufferCount + 2; ++step, ms += 8) {
                QVERIFY(scene.frame(ms));
                QVERIFY(comp.activeWobblyForView(vid) != nullptr);
                QCOMPARE(comp.activeWobblyForView(vid)->isDrawnByShaderOn(comp.outputs().hot(scene.out)->bitIndex),
                         draws);
                pictures.push_back(scene.picture());
                if (draws) {
                    double localX = 0.0;
                    double localY = 0.0;
                    const SurfaceId hit = comp.surfaceAt(geometry.x + 150.0, geometry.y + 40.0, localX, localY);
                    QVERIFY(hit.isValid() && hit != shader.surface);
                    QVERIFY(std::abs(localX - 50.0) < 0.01 && std::abs(localY - 20.0) < 0.01);
                    QCOMPARE(pictures.back().pixel(geometry.x + 150, geometry.y + 40), qRgb(0x20, 0xE0, 0x20));
                }
            }
        }
        QVERIFY(scene.renderer.removePassStage(stage));
        wl_subsurface_destroy(subsurface);
        wl_surface_destroy(sub.surface);
        sub.buffer.destroy();
        win.destroy();
    }
    QCOMPARE(partial.size(), full.size());
    for (std::size_t i = 0; i < partial.size(); ++i) {
        QVERIFY2(!partial[i].isNull() && partial[i] == full[i], qPrintable(QString::number(i)));
    }
}

/// A shader can draw a window on one output only. Each output is right in the first frame, and the input goes with it.
void Phase12EffectsTest::eachOutputShowsAWobblingWindowInOneWay_data()
{
    QTest::addColumn<bool>("isMirrored");
    QTest::newRow("from the first output") << false;
    QTest::newRow("from the second output") << true;
}

void Phase12EffectsTest::eachOutputShowsAWobblingWindowInOneWay()
{
    QFETCH(const bool, isMirrored); // The window starts on the output that is planned last.
    std::vector<QImage> partial;
    std::vector<QImage> full;
    for (const bool repaintsAll : {false, true}) {
        std::vector<QImage>& pictures = repaintsAll ? full : partial;
        MorphPixels scene;
        scene.repaintsAll = repaintsAll;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(1.0, /*twoOutputs=*/true));
        Compositor& comp = scene.comp;
        const std::vector<OutputId> outputs(comp.outputs().ids().begin(), comp.outputs().ids().end());
        const OutputId start = isMirrored ? outputs[1] : outputs[0];
        const OutputId other = isMirrored ? outputs[0] : outputs[1];
        const auto moveTo = [&](std::uint32_t time, double x, double y) {
            comp.injectPointerMotionAbsolute(time, isMirrored ? 1280.0 - x : x, y);
        };
        TestToplevel win;
        win.windowGeometry = RectI{0, 0, 200, 120};
        QVERIFY(win.map(scene.client, comp, 200, 120, 0xFFCC3344u));
        ColorSurface sub;
        QVERIFY(sub.create(scene.client));
        wl_subsurface* const subsurface =
            wl_subcompositor_get_subsurface(scene.client.subcompositor, sub.surface, win.surface);
        wl_subsurface_set_position(subsurface, isMirrored ? -100 : 100, 60); // It reaches out of the main surface.
        QVERIFY(sub.show(scene.client, 200, 100, 0xFF20E020u));
        scene.recolor(win, 0xFFCC3344u);
        const ViewId vid = comp.views().ids().front();
        QVERIFY(comp.setViewGeometry(vid, RectI{isMirrored ? 660 : 420, 20, 200, 120}, false));
        QVERIFY(scene.frame(0, true));
        struct Shader
        {
            SurfaceId surface;
            std::vector<OutputId> drawsOn;
        } shader{comp.views().hot(vid)->surface, {}};
        const std::uint64_t stage = scene.renderer.addPassStage(
            PassStageKind::SurfaceDecoration,
            [](void* data, const Compositor&, FramePlan&, OutputFramePlan& plan) {
                const Shader& self = *static_cast<const Shader*>(data);
                if (std::ranges::contains(self.drawsOn, plan.output)) {
                    std::erase_if(plan.draws, [&](const QuadDrawItem& draw) {
                        return draw.surface == self.surface;
                    });
                }
            },
            &shader);
        scene.animate();
        EffectsConfig fx = comp.effectsConfig();
        fx.wobblyEnabled = true;
        comp.setEffectsConfig(fx);

        std::uint64_t ms = 8;
        // Renders a frame. Each output has the subsurface in the place that its own shader gives, for the input too.
        const auto isRight = [&](const std::vector<OutputId>& flatOn) {
            const bool isRendered = scene.frame(ms);
            ms += 8;
            const WobblyMesh* const mesh = comp.activeWobblyForView(vid);
            if (!isRendered || mesh == nullptr) {
                return false;
            }
            for (const OutputId id : outputs) {
                const OutputHot& output = *comp.outputs().hot(id);
                if (mesh->isDrawnByShaderOn(output.bitIndex) != std::ranges::contains(flatOn, id)) {
                    return false;
                }
                const QImage image = scene.picture(id);
                pictures.push_back(image);
                if (image.isNull()) {
                    return false;
                }
                const auto isSub = [&](int x, int y) {
                    return image.pixel(x, y) == qRgb(0x20, 0xE0, 0x20);
                };
                for (int y = 4; y < image.height() - 4; y += 7) {
                    for (int x = 4; x < image.width() - 4; x += 7) {
                        const bool shown = isSub(x, y);
                        if (isSub(x - 3, y - 3) != shown || isSub(x + 3, y - 3) != shown || isSub(x - 3, y + 3) != shown
                            || isSub(x + 3, y + 3) != shown) {
                            continue; // The edge
                        }
                        double localX = 0.0;
                        double localY = 0.0;
                        const SurfaceId hit = comp.surfaceAt(output.logicalGeometry.x + x + 0.5,
                                                             output.logicalGeometry.y + y + 0.5, localX, localY);
                        if ((hit.isValid() && hit != shader.surface) != shown) {
                            qWarning("output %u, %d ms: %d, %d", output.bitIndex, static_cast<int>(ms), x, y);
                            return false;
                        }
                    }
                }
            }
            return true;
        };

        // Both surfaces are on both outputs. In the first frames, only the flat place of the main surface is.
        moveTo(10, 430.0, 30.0);
        QVERIFY(comp.beginInteractiveMove(vid, BTN_LEFT));
        moveTo(20, 530.0, 230.0);
        const std::vector<OutputId> none;
        for (const std::vector<OutputId>& drawsOn :
             {{start}, none, outputs, none, {start}, {other}, {start}, outputs}) {
            shader.drawsOn = drawsOn;
            for (int step = 0; step < 2; ++step) {
                QVERIFY(isRight(drawsOn));
            }
        }
        // The main surface leaves an output in the frame in which the shader ends. The old report of that output is
        // void.
        QVERIFY(comp.setWobblyMeshDrawnByShader(vid, start, false));
        QVERIFY(comp.setWobblyMeshDrawnByShader(vid, other, std::nullopt));
        QVERIFY(!comp.activeWobblyForView(vid)->isDrawnByShaderOn(comp.outputs().hot(other)->bitIndex));
        // Only the subsurface is on the other output then, and that output follows the first one.
        moveTo(30, 425.0, 230.0);
        const auto mainIsOnTheOther = [&] {
            const WobblyMesh* const mesh = comp.activeWobblyForView(vid);
            return mesh && (isMirrored ? mesh->boundingBox().x < 640 : mesh->boundingBox().right64() > 640);
        };
        for (int step = 0; step < 300 && mainIsOnTheOther(); ++step, ms += 8) {
            QVERIFY(scene.frame(ms));
        }
        moveTo(40, 425.0, 60.0);
        QVERIFY(isRight(outputs));
        QVERIFY(!mainIsOnTheOther());
        QCOMPARE(comp.views().hot(vid)->geometry.intersects(comp.outputs().hot(other)->logicalGeometry), false);
        for (const std::vector<OutputId>& drawsOn : {none, outputs, none, outputs}) {
            shader.drawsOn = drawsOn;
            for (int step = 0; step < 2; ++step) {
                QVERIFY(isRight(drawsOn));
            }
        }
        // The window leaves the other output, and nothing of it stays there.
        moveTo(50, 150.0, 60.0);
        for (int step = 0; step < 40; ++step) {
            QVERIFY(scene.frame(ms));
            ms += 8;
            pictures.push_back(scene.picture(other));
        }
        QCOMPARE(pictures.back().pixel(isMirrored ? 629 : 10, 130), qRgb(0, 0, 0xFF));
        QVERIFY(scene.renderer.removePassStage(stage));
        wl_subsurface_destroy(subsurface);
        wl_surface_destroy(sub.surface);
        sub.buffer.destroy();
        win.destroy();
    }
    QCOMPARE(partial.size(), full.size());
    for (std::size_t i = 0; i < partial.size(); ++i) {
        QVERIFY2(!partial[i].isNull() && partial[i] == full[i], qPrintable(QString::number(i)));
    }
}

void Phase12EffectsTest::aPartOfAWobblyMeshIsTheSameSurface()
{
    WobblyMesh mesh;
    mesh.init(ViewId{}, RectI{100, 50, 300, 200}, 0.15f, 0.8f);
    for (std::size_t point = 0; point < WobblyMesh::VertexCount; ++point) {
        mesh.posX[point] += static_cast<float>((point * 7) % 13);
        mesh.posY[point] -= static_cast<float>((point * 5) % 11);
    }
    WobblyMesh part = mesh;
    cutBicubic(part.posX, 0.2f, 0.3f, 0.7f, 0.9f);
    cutBicubic(part.posY, 0.2f, 0.3f, 0.7f, 0.9f);
    // The part of the part that is as large as the mesh. It goes outside of the part.
    WobblyMesh back = part;
    const auto whole = [](float begin, float end) {
        return std::pair{-begin / (end - begin), (1.0f - begin) / (end - begin)};
    };
    const auto [u0, u1] = whole(0.2f, 0.7f);
    const auto [v0, v1] = whole(0.3f, 0.9f);
    cutBicubic(back.posX, u0, v0, u1, v1);
    cutBicubic(back.posY, u0, v0, u1, v1);
    for (float v = 0.0f; v <= 1.0f; v += 0.125f) {
        for (float u = 0.0f; u <= 1.0f; u += 0.125f) {
            float x = 0.0f;
            float y = 0.0f;
            float partX = 0.0f;
            float partY = 0.0f;
            mesh.evaluateBicubic(0.2f + 0.5f * u, 0.3f + 0.6f * v, x, y);
            part.evaluateBicubic(u, v, partX, partY);
            QVERIFY(std::abs(x - partX) < 0.01f && std::abs(y - partY) < 0.01f);
            mesh.evaluateBicubic(u, v, x, y);
            back.evaluateBicubic(u, v, partX, partY);
            QVERIFY(std::abs(x - partX) < 0.05f && std::abs(y - partY) < 0.05f);
        }
    }
}

void Phase12EffectsTest::aWobblingWindowHasTheShapeOfItsMesh_data()
{
    QTest::addColumn<bool>("hdr");
    QTest::addColumn<bool>("colorDescription");
    QTest::newRow("sdr") << false << false;
    QTest::newRow("hdr") << true << false;
    QTest::newRow("color description") << false << true;
}

void Phase12EffectsTest::aWobblingWindowHasTheShapeOfItsMesh()
{
    QFETCH(bool, hdr);
    QFETCH(bool, colorDescription);
    MorphPixels scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
    }
    QVERIFY(scene.init());
    Compositor& comp = scene.comp;
    if (hdr) {
        QVERIFY(comp.setOutputHdr(scene.out, true));
    }
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 240, 200, 0xFFCC3344u));
    const ViewId vid = comp.views().ids().front();
    if (colorDescription) {
        SurfaceHot* const sh = comp.surfaces().hot(comp.views().hot(vid)->surface);
        sh->committed.hasColorDescription = true;
        sh->committed.colorDescription = makeHdrPqImageDescription(1000.0f, 400.0f, 0.005f, 203.0f);
    }
    QVERIFY(comp.setViewGeometry(vid, RectI{40, 80, 240, 200}, false));
    QVERIFY(scene.frame(0, true));
    const QRgb color = scene.picture().pixel(100, 180);
    scene.animate();
    EffectsConfig fx = comp.effectsConfig();
    fx.wobblyEnabled = true;
    comp.setEffectsConfig(fx);
    comp.injectPointerMotionAbsolute(10, 270.0, 270.0);
    QVERIFY(comp.beginInteractiveMove(vid, BTN_LEFT));
    comp.injectPointerMotionAbsolute(20, 420.0, 330.0);
    QVERIFY(scene.frame(16));
    const WobblyMesh* const mesh = comp.activeWobblyForView(vid);
    QVERIFY(mesh != nullptr);
    QPolygonF outline;
    const auto add = [&](float u, float v) {
        float x = 0.0f;
        float y = 0.0f;
        mesh->evaluateBicubic(u, v, x, y);
        outline << QPointF(x, y);
    };
    for (int i = 0; i < 40; ++i) {
        add(static_cast<float>(i) / 40.0f, 0.0f);
    }
    for (int i = 0; i < 40; ++i) {
        add(1.0f, static_cast<float>(i) / 40.0f);
    }
    for (int i = 0; i < 40; ++i) {
        add(1.0f - static_cast<float>(i) / 40.0f, 1.0f);
    }
    for (int i = 0; i < 40; ++i) {
        add(0.0f, 1.0f - static_cast<float>(i) / 40.0f);
    }
    const QImage image = scene.picture();
    int inside = 0;
    int wrong = 0;
    for (int y = 0; y < image.height(); ++y) {
        for (int x = 0; x < image.width(); ++x) {
            const bool isIn = outline.containsPoint(QPointF(x + 0.5, y + 0.5), Qt::OddEvenFill);
            inside += isIn ? 1 : 0;
            wrong += isIn != (image.pixel(x, y) == color) ? 1 : 0;
        }
    }
    const RectI box = mesh->boundingBox();
    QVERIFY(box.width * box.height > inside + 5000); // The mesh is far from a rectangle.
    QVERIFY2(wrong < 1000, qPrintable(QString::number(wrong)));
    comp.endInteractiveGrab(false);
    win.destroy();
}

void Phase12EffectsTest::aSubsurfaceOutsideOfAWobblingWindowIsRepainted_data()
{
    QTest::addColumn<QString>("end");
    QTest::newRow("at rest") << QStringLiteral("rest");
    QTest::newRow("shaded") << QStringLiteral("shaded");
    QTest::newRow("closed") << QStringLiteral("closed");
    QTest::newRow("excluded") << QStringLiteral("excluded");
}

/// The bounds of the mesh do not hold a subsurface that reaches out of the main surface.
void Phase12EffectsTest::aSubsurfaceOutsideOfAWobblingWindowIsRepainted()
{
    QFETCH(QString, end);
    // The same scene runs two times. A full repaint between the partial frames would hide damage that is missing.
    std::vector<QImage> partial;
    std::vector<QImage> full;
    for (const bool repaintsAll : {false, true}) {
        std::vector<QImage>& pictures = repaintsAll ? full : partial;
        MorphPixels scene;
        scene.repaintsAll = repaintsAll;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init());
        Compositor& comp = scene.comp;
        TestToplevel win;
        win.windowGeometry = RectI{0, 0, 120, 100};
        QVERIFY(win.map(scene.client, comp, 120, 100, 0xFFCC3344u));
        ColorSurface sub;
        QVERIFY(sub.create(scene.client));
        wl_subsurface* const subsurface =
            wl_subcompositor_get_subsurface(scene.client.subcompositor, sub.surface, win.surface);
        wl_subsurface_set_position(subsurface, 115, 20);
        QVERIFY(sub.show(scene.client, 80, 60, 0xFF20E020u));
        scene.recolor(win, 0xFFCC3344u);
        const ViewId vid = comp.views().ids().front();
        QVERIFY(comp.setViewGeometry(vid, RectI{20, 180, 120, 100}, false));
        QVERIFY(scene.frame(0, true));
        scene.animate();
        EffectsConfig fx = comp.effectsConfig();
        fx.wobblyEnabled = true;
        comp.setEffectsConfig(fx);
        comp.injectPointerMotionAbsolute(10, 25.0, 185.0);
        QVERIFY(comp.beginInteractiveMove(vid, BTN_LEFT));
        // The place of the subsurface without the mesh is outside the output, and the mesh follows late.
        comp.injectPointerMotionAbsolute(20, 565.0, 185.0);
        QVERIFY(comp.views().hot(vid)->geometry.x + 115 >= 640);
        QVERIFY(scene.frame(8));
        const QImage late = scene.picture();
        QVERIFY(countSolid(late, 0xFF20E020u).window > 1000);
        pictures.push_back(late);
        double sumX = 0.0;
        double sumY = 0.0;
        int green = 0;
        for (int y = 0; y < late.height(); ++y) {
            for (int x = 0; x < late.width(); ++x) {
                if (late.pixel(x, y) == qRgb(0x20, 0xE0, 0x20)) {
                    sumX += x;
                    sumY += y;
                    ++green;
                }
            }
        }
        double localX = 0.0;
        double localY = 0.0;
        ViewId hitView;
        const SurfaceId hit = comp.surfaceAt(sumX / green, sumY / green, localX, localY, &hitView);
        QVERIFY(hit.isValid() && hit != comp.views().hot(vid)->surface);
        QVERIFY(hitView == vid);
        QVERIFY(localX > 10.0 && localX < 70.0 && localY > 10.0 && localY < 50.0);
        // The mesh is still far from the new place when the wobble stops early.
        comp.injectPointerMotionAbsolute(30, end == QStringLiteral("rest") ? 275.0 : 25.0, 185.0);
        comp.endInteractiveGrab(false);
        int steps = 0;
        // The last pass shows the frame that ends the wobble.
        std::uint64_t ms = 16;
        for (; comp.activeWobblyForView(vid); ms += 8) {
            QVERIFY(ms < 4000);
            if (steps == 4 && end == QStringLiteral("shaded")) {
                QVERIFY(comp.setViewShaded(vid, true));
            } else if (steps == 4 && end == QStringLiteral("excluded")) {
                QVERIFY(comp.setViewAnimationsExcluded(vid, true));
            } else if (steps == 4 && end == QStringLiteral("closed")) {
                wl_surface_attach(win.surface, nullptr, 0, 0);
                wl_surface_commit(win.surface);
                pumpWayland(scene.client.display, comp, 6);
            }
            QCOMPARE(comp.activeWobblyForView(vid) == nullptr, steps == 4 && end != QStringLiteral("rest"));
            QVERIFY(scene.frame(ms));
            pictures.push_back(scene.picture());
            ++steps;
        }
        QVERIFY(end == QStringLiteral("rest") ? steps > 5 : steps == 5);
        // Each buffer comes again, and none has a trail.
        for (std::size_t buffer = 0; buffer < HeadlessSwapchain::BufferCount; ++buffer, ms += 8) {
            comp.damageGlobalRect(RectI{0, 0, 1, 1});
            QVERIFY(scene.frame(ms));
            pictures.push_back(scene.picture());
        }
        wl_subsurface_destroy(subsurface);
        wl_surface_destroy(sub.surface);
        sub.buffer.destroy();
        win.destroy();
    }
    QCOMPARE(partial.size(), full.size());
    for (std::size_t i = 0; i < partial.size(); ++i) {
        QVERIFY2(!partial[i].isNull() && partial[i] == full[i], qPrintable(QString::number(i)));
    }
}

void Phase12EffectsTest::theWholeWindowIsOnTheWobblyMesh_data()
{
    QTest::addColumn<bool>("hdr");
    QTest::newRow("sdr") << false;
    QTest::newRow("hdr") << true;
}

/// A subsurface, for example a video, moves with the window around it. No morph runs here.
void Phase12EffectsTest::theWholeWindowIsOnTheWobblyMesh()
{
    QFETCH(bool, hdr);
    MorphPixels scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
    }
    QVERIFY(scene.init());
    Compositor& comp = scene.comp;
    if (hdr) {
        QVERIFY(comp.setOutputHdr(scene.out, true));
    }
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 240, 200, 0xFFCC3344u));
    ColorSurface sub;
    QVERIFY(sub.create(scene.client));
    wl_subsurface* const subsurface =
        wl_subcompositor_get_subsurface(scene.client.subcompositor, sub.surface, win.surface);
    wl_subsurface_set_position(subsurface, 140, 120);
    QVERIFY(sub.show(scene.client, 80, 60, 0xFF20E020u));
    scene.recolor(win, 0xFFCC3344u);
    const ViewId vid = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(vid, RectI{80, 80, 240, 200}, false));
    QVERIFY(scene.frame(0, true));
    const QRgb windowColor = scene.picture().pixel(100, 100);
    const QRgb subColor = scene.picture().pixel(260, 230);
    QVERIFY(windowColor != subColor);
    scene.animate();
    EffectsConfig fx = comp.effectsConfig();
    fx.wobblyEnabled = true;
    comp.setEffectsConfig(fx);
    comp.injectPointerMotionAbsolute(10, 100.0, 90.0);
    QVERIFY(comp.beginInteractiveMove(vid, BTN_LEFT));
    float farthest = 0.0f;
    int hitsOfMain = 0;
    int hitsOfSub = 0;
    for (const std::uint64_t ms : {16, 32, 48, 64}) {
        comp.injectPointerMotionAbsolute(static_cast<std::uint32_t>(10 + ms), 100.0 + 2.0 * static_cast<double>(ms),
                                         90.0 + static_cast<double>(ms));
        QVERIFY(scene.frame(ms));
        const WobblyMesh* const mesh = comp.activeWobblyForView(vid);
        QVERIFY(mesh != nullptr);
        QVERIFY(comp.activeLayoutCrossfadeForView(vid) == nullptr);
        const QImage image = scene.picture();
        QVERIFY(scene.fullRepaintIsTheSame(ms));
        const auto colorAt = [&](float x, float y) {
            float meshX = 0.0f;
            float meshY = 0.0f;
            mesh->evaluateBicubic(x / 240.0f, y / 200.0f, meshX, meshY);
            // The pointer hits what the picture shows there.
            double localX = 0.0;
            double localY = 0.0;
            const SurfaceId hit = comp.surfaceAt(meshX, meshY, localX, localY);
            const bool isMain = hit == comp.views().hot(vid)->surface;
            if (!hit.isValid() || std::abs(localX - (isMain ? x : x - 140.0f)) > 0.5
                || std::abs(localY - (isMain ? y : y - 120.0f)) > 0.5) {
                return qRgb(0, 0, 0);
            }
            ++(isMain ? hitsOfMain : hitsOfSub);
            const RectI flat = comp.views().hot(vid)->geometry;
            farthest = std::max(farthest, std::abs(meshX - (static_cast<float>(flat.x) + x)));
            return image.pixel(static_cast<int>(meshX), static_cast<int>(meshY));
        };
        for (const auto& [x, y] : {std::pair{143.0f, 123.0f}, {217.0f, 123.0f}, {143.0f, 177.0f}, {180.0f, 150.0f}}) {
            QCOMPARE(colorAt(x, y), subColor);
        }
        for (const auto& [x, y] : {std::pair{137.0f, 150.0f}, {180.0f, 117.0f}, {223.0f, 150.0f}, {180.0f, 183.0f}}) {
            QCOMPARE(colorAt(x, y), windowColor);
        }
    }
    QCOMPARE(hitsOfMain, 16);
    QCOMPARE(hitsOfSub, 16);
    QVERIFY(farthest > 8.0f); // A flat subsurface would miss its places.
    comp.endInteractiveGrab(false);
    wl_subsurface_destroy(subsurface);
    wl_surface_destroy(sub.surface);
    sub.buffer.destroy();
    win.destroy();
}

void Phase12EffectsTest::theOverviewShowsAMorphingWindowSolid()
{
    MorphPixels scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
    }
    QVERIFY(scene.init());
    Compositor& comp = scene.comp;
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 160, 120, 0xFFCC3344u));
    const ViewId vid = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(vid, RectI{20, 20, 160, 120}, false));
    comp.setWorkspaceOverview(true);
    for (std::uint64_t ms = 0; ms <= 2000; ms += 100) {
        QVERIFY(scene.frame(ms, true));
    }
    const auto solidPixels = [&] {
        const QImage image = scene.picture();
        int count = 0;
        for (int y = 0; y < image.height(); ++y) {
            for (int x = 0; x < image.width(); ++x) {
                count += image.pixel(x, y) == qRgb(0xCC, 0x33, 0x44) ? 1 : 0;
            }
        }
        return count;
    };
    const int atRest = solidPixels();
    QVERIFY(atRest > 500);
    scene.animate();
    QVERIFY(comp.setViewGeometry(vid, RectI{400, 300, 160, 120}, false));
    for (const std::uint64_t ms : {2030, 2060, 2120}) {
        comp.setClockOverrideNs(MorphPixels::kStartNs + ms * 1'000'000ULL);
        (void)scene.renderer.renderFrame(comp, ++scene.frameMs, false);
        const QImage step = scene.picture();
        QVERIFY(scene.frame(ms, true));
        QCOMPARE(scene.picture(), step); // A step repaints all that changed.
        QVERIFY(comp.activeLayoutCrossfadeForView(vid) != nullptr);
        const int now = solidPixels();
        QVERIFY2(now > atRest * 3 / 4, qPrintable(QStringLiteral("%1 of %2 pixels").arg(now).arg(atRest)));
    }
    win.destroy();
}

void Phase12EffectsTest::aMorphShowsNothingBehindTheWindow_data()
{
    QTest::addColumn<std::uint32_t>("color");
    QTest::addColumn<double>("scale");
    QTest::addColumn<bool>("hdr");
    QTest::addColumn<bool>("tilted");
    QTest::addColumn<float>("multiplier"); // Of wp_alpha_modifier_v1
    QTest::addColumn<bool>("opaqueRegion");
    QTest::newRow("solid") << 0xFFCC3344u << 1.0 << false << false << 1.0f << false;
    QTest::newRow("translucent") << 0x80401020u << 1.0 << false << false << 1.0f << false;
    QTest::newRow("fractional scale") << 0x80401020u << 1.25 << false << false << 1.0f << false;
    QTest::newRow("hdr") << 0xFFCC3344u << 1.0 << true << false << 1.0f << false;
    QTest::newRow("hdr translucent") << 0x80401020u << 1.0 << true << false << 1.0f << false;
    QTest::newRow("tilted") << 0x80401020u << 1.0 << false << true << 1.0f << false;
    QTest::newRow("half opacity") << 0xFFCC3344u << 1.0 << false << false << 0.5f << false;
    QTest::newRow("opaque region") << 0x00CC3344u << 1.0 << false << false << 1.0f << true;
}

/// The old picture and the new one are the same here, so each step looks as the window at rest.
void Phase12EffectsTest::aMorphShowsNothingBehindTheWindow()
{
    QFETCH(std::uint32_t, color);
    QFETCH(double, scale);
    QFETCH(bool, hdr);
    QFETCH(bool, tilted);
    QFETCH(float, multiplier);
    QFETCH(bool, opaqueRegion);
    MorphPixels scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
    }
    QVERIFY(scene.init(scale));
    Compositor& comp = scene.comp;
    if (hdr) {
        QVERIFY(comp.setOutputHdr(scene.out, true));
    }
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 160, 120, color));
    const ViewId vid = comp.views().ids().front();
    const RectI from{20, 20, 160, 120};
    QVERIFY(comp.setViewGeometry(vid, from, false));
    SurfaceHot* const surface = comp.surfaces().hot(comp.views().hot(vid)->surface);
    surface->committed.alphaMultiplier = multiplier;
    comp.scene().setOpacity(surface->contentNode, multiplier);
    if (opaqueRegion) {
        wl_region* const region = wl_compositor_create_region(scene.client.compositor);
        wl_region_add(region, 0, 0, 160, 120);
        wl_surface_set_opaque_region(win.surface, region);
        wl_region_destroy(region);
        scene.recolor(win, color);
    }
    if (tilted) {
        Transform3DState tr;
        tr.view = vid;
        tr.active = true;
        tr.rotateYDeg = 20.0f;
        comp.setViewTransform3D(vid, tr);
    }
    QVERIFY(scene.frame(0, true));
    const QRgb rest = scene.picture().pixel(scene.pixelAt(100, 80));
    scene.animate();
    QVERIFY(comp.setViewGeometry(vid, RectI{200, 140, 240, 200}, false));
    for (const std::uint64_t ms : {1, 30, 60, 90, 120, 160}) {
        QVERIFY(scene.frame(ms));
        const LayoutCrossfadeState* const cf = comp.activeLayoutCrossfadeForView(vid);
        QVERIFY(cf != nullptr);
        const RectI shown = cf->interpolatedRect();
        const QImage image = scene.picture();
        const QRgb pixel = image.pixel(scene.pixelAt(shown.x + shown.width / 2.0, shown.y + shown.height / 2.0));
        const Premultiplied expected{double(qRed(rest)), double(qGreen(rest)), double(qBlue(rest)), 255.0};
        QVERIFY2(difference(pixel, expected) <= 1.0, described(pixel, expected).constData());
        if (tilted) {
            // The near side of the window reaches past its rect.
            int outside = 0;
            for (int y = 0; y < image.height(); ++y) {
                for (int x = 0; x < image.width(); ++x) {
                    outside += !shown.contains(x, y) && difference(image.pixel(x, y), expected) <= 1.0 ? 1 : 0;
                }
            }
            QVERIFY(outside > 0);
        }
        // A step repaints all that changed.
        QVERIFY(scene.frame(ms, true));
        QCOMPARE(scene.picture(), image);
    }
    win.destroy();
}

void Phase12EffectsTest::aMorphMixesTheOldAndTheNewPicture_data()
{
    QTest::addColumn<std::uint32_t>("before");
    QTest::addColumn<std::uint32_t>("after");
    QTest::addColumn<std::uint32_t>("child"); // A subsurface that the new picture has. 0 is none.
    QTest::newRow("solid") << 0xFFCC3344u << 0xFF22BB44u << 0u;
    QTest::newRow("to translucent") << 0xFFCC3344u << 0x60004000u << 0u;
    QTest::newRow("from translucent") << 0x60400000u << 0xFF22BB44u << 0u;
    QTest::newRow("two surfaces") << 0xFFCC3344u << 0x80004000u << 0x80006000u;
}

void Phase12EffectsTest::aMorphMixesTheOldAndTheNewPicture()
{
    QFETCH(std::uint32_t, before);
    QFETCH(std::uint32_t, after);
    QFETCH(std::uint32_t, child);
    MorphPixels scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
    }
    QVERIFY(scene.init());
    Compositor& comp = scene.comp;
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 160, 120, before));
    const ViewId vid = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(vid, RectI{20, 20, 160, 120}, false));
    QVERIFY(scene.frame(0, true));
    scene.animate();
    QVERIFY(comp.setViewGeometry(vid, RectI{200, 140, 240, 200}, false));
    QVERIFY(scene.frame(1));

    ColorSurface sub;
    wl_subsurface* subsurface = nullptr;
    if (child != 0) {
        QVERIFY(sub.create(scene.client));
        subsurface = wl_subcompositor_get_subsurface(scene.client.subcompositor, sub.surface, win.surface);
        wl_subsurface_set_position(subsurface, 40, 30);
        QVERIFY(sub.show(scene.client, 80, 60, child));
    }
    scene.recolor(win, after);
    const Premultiplied background{0.0, 0.0, 255.0, 255.0};
    const Premultiplied whole = child != 0 ? over(premultiplied(child), premultiplied(after)) : premultiplied(after);
    for (const std::uint64_t ms : {30, 60, 90, 120}) {
        QVERIFY(scene.frame(ms));
        const LayoutCrossfadeState* const cf = comp.activeLayoutCrossfadeForView(vid);
        QVERIFY(cf != nullptr);
        const RectI shown = cf->interpolatedRect();
        const QImage image = scene.picture();
        const QRgb middle = image.pixel(shown.x + shown.width / 2, shown.y + shown.height / 2);
        const Premultiplied expected =
            over(mixed(premultiplied(before), whole, std::clamp(cf->progress, 0.0f, 1.0f)), background);
        QVERIFY2(difference(middle, expected) <= 1.5, described(middle, expected).constData());
        const QRgb corner = image.pixel(shown.x + 6, shown.y + 6);
        const Premultiplied outsideChild =
            over(mixed(premultiplied(before), premultiplied(after), std::clamp(cf->progress, 0.0f, 1.0f)), background);
        QVERIFY2(difference(corner, outsideChild) <= 1.5, described(corner, outsideChild).constData());
    }
    if (subsurface) {
        wl_subsurface_destroy(subsurface);
        wl_surface_destroy(sub.surface);
        sub.buffer.destroy();
    }
    win.destroy();
}

void Phase12EffectsTest::aMorphShowsAPopupOnceAndSolid_data()
{
    QTest::addColumn<bool>("hasSubsurface");
    QTest::newRow("one surface") << false;
    QTest::newRow("with a subsurface") << true;
}

/// A popup keeps its size and is above the window, so it is not in the mix of the two pictures.
void Phase12EffectsTest::aMorphShowsAPopupOnceAndSolid()
{
    QFETCH(bool, hasSubsurface);
    MorphPixels scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
    }
    QVERIFY(scene.init());
    Compositor& comp = scene.comp;
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 160, 120, 0xFFCC3344u, false, WL_SHM_FORMAT_XRGB8888));
    const ViewId vid = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(vid, RectI{20, 20, 160, 120}, false));
    ColorSurface sub;
    wl_subsurface* subsurface = nullptr;
    if (hasSubsurface) {
        QVERIFY(sub.create(scene.client));
        subsurface = wl_subcompositor_get_subsurface(scene.client.subcompositor, sub.surface, win.surface);
        wl_subsurface_set_position(subsurface, 10, 10);
        QVERIFY(sub.show(scene.client, 50, 40, 0xFFCC3344u));
        scene.recolor(win, 0xFFCC3344u);
    }
    TestPopup popup;
    QVERIFY(popup.show(scene.client, comp, win, RectI{100, 60, 40, 40}, 0xFF20E020u));
    QVERIFY(scene.frame(0, true));
    QCOMPARE(scene.picture().pixel(20 + 110, 20 + 70), qRgb(0x20, 0xE0, 0x20));
    scene.animate();
    QVERIFY(comp.setViewGeometry(vid, RectI{20, 20, 480, 360}, false));
    QVERIFY(scene.frame(1));
    QVERIFY(comp.activeLayoutCrossfadeForView(vid) != nullptr);
    // A copy of one texture keeps the format of the client. A popup does not make the slower composite necessary.
    QCOMPARE(comp.activeLayoutCrossfadeForView(vid)->snapshotFormatFlags,
             hasSubsurface ? QuadFormatFlags::None : QuadFormatFlags::IgnoreAlpha);
    for (const std::uint64_t ms : {30, 60, 90, 120}) {
        QVERIFY(scene.frame(ms));
        const LayoutCrossfadeState* const cf = comp.activeLayoutCrossfadeForView(vid);
        QVERIFY(cf != nullptr);
        // The client does not draw the new size, so its content goes back to its own size at the end.
        const RectI shown = cf->liveMap(comp.views().hot(vid)->geometry, RectI{0, 0, 160, 120}).contentTo;
        const QImage image = scene.picture();
        const RectI at = stretchedIn(RectI{120, 80, 1, 1}, RectI{20, 20, 160, 120}, shown);
        int popupPixels = 0;
        for (int y = shown.y + 2; y < shown.bottom() - 2; ++y) {
            for (int x = shown.x + 2; x < shown.right() - 2; ++x) {
                const bool inPopup = RectI{at.x, at.y, 40, 40}.contains(x, y);
                const bool nearEdge = !RectI{at.x + 2, at.y + 2, 36, 36}.contains(x, y)
                    && RectI{at.x - 2, at.y - 2, 44, 44}.contains(x, y);
                if (nearEdge) {
                    continue;
                }
                const Premultiplied expected = premultiplied(inPopup ? 0xFF20E020u : 0xFFCC3344u);
                QVERIFY2(difference(image.pixel(x, y), expected) <= 1.0,
                         described(image.pixel(x, y), expected).constData());
                popupPixels += inPopup ? 1 : 0;
            }
        }
        QCOMPARE(popupPixels, 36 * 36);
    }
    popup.destroy();
    if (subsurface) {
        wl_subsurface_destroy(subsurface);
        wl_surface_destroy(sub.surface);
        sub.buffer.destroy();
    }
    win.destroy();
}

/// A window that only moves has the same pixels at each step.
void Phase12EffectsTest::aMovedWindowKeepsEachPixel()
{
    MorphPixels scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
    }
    QVERIFY(scene.init());
    Compositor& comp = scene.comp;
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 160, 120, 0xFF000000u));
    const auto colorAt = [](int x, int y) {
        return 0xFF000000u | ((static_cast<std::uint32_t>(x * 7919 + y * 104729) * 2654435761u) >> 8);
    };
    for (int y = 0; y < 120; ++y) {
        for (int x = 0; x < 160; ++x) {
            win.buf.pixels[y * 160 + x] = colorAt(x, y);
        }
    }
    wl_surface_attach(win.surface, win.buf.buffer, 0, 0);
    wl_surface_damage_buffer(win.surface, 0, 0, 160, 120);
    wl_surface_commit(win.surface);
    pumpWayland(scene.client.display, comp, 6);
    const ViewId vid = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(vid, RectI{20, 20, 160, 120}, false));
    QVERIFY(scene.frame(0, true));
    scene.animate();
    QVERIFY(comp.setViewGeometry(vid, RectI{301, 217, 160, 120}, false));
    for (const std::uint64_t ms : {30, 60, 90, 120}) {
        QVERIFY(scene.frame(ms));
        const LayoutCrossfadeState* const cf = comp.activeLayoutCrossfadeForView(vid);
        QVERIFY(cf != nullptr);
        const RectI shown = cf->interpolatedRect();
        QCOMPARE(shown.width, 160);
        const QImage image = scene.picture();
        for (int y = 0; y < 120; ++y) {
            for (int x = 0; x < 160; ++x) {
                const QRgb pixel = image.pixel(shown.x + x, shown.y + y);
                const Premultiplied expected = premultiplied(colorAt(x, y));
                QVERIFY2(difference(pixel, expected) <= 1.0, described(pixel, expected).constData());
            }
        }
    }
    win.destroy();
}

void Phase12EffectsTest::morphsThatOverlapShowEachOther()
{
    MorphPixels scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
    }
    QVERIFY(scene.init());
    Compositor& comp = scene.comp;
    constexpr std::uint32_t kLower = 0x80800000u;
    constexpr std::uint32_t kUpper = 0x80008000u;
    TestToplevel lower;
    TestToplevel upper;
    QVERIFY(lower.map(scene.client, comp, 160, 120, kLower));
    const ViewId lowerId = comp.views().ids().front();
    QVERIFY(upper.map(scene.client, comp, 160, 120, kUpper));
    ViewId upperId;
    for (const ViewId id : comp.views().ids()) {
        upperId = id != lowerId ? id : upperId;
    }
    QVERIFY(comp.setViewGeometry(lowerId, RectI{20, 20, 160, 120}, false));
    QVERIFY(comp.setViewGeometry(upperId, RectI{60, 50, 160, 120}, false));
    QVERIFY(scene.frame(0, true));
    scene.animate();
    QVERIFY(comp.setViewGeometry(lowerId, RectI{220, 120, 240, 200}, false));
    QVERIFY(comp.setViewGeometry(upperId, RectI{260, 150, 240, 200}, false));
    const Premultiplied background{0.0, 0.0, 255.0, 255.0};
    const Premultiplied both = over(premultiplied(kUpper), over(premultiplied(kLower), background));
    const Premultiplied one = over(premultiplied(kLower), background);
    for (const std::uint64_t ms : {30, 60, 90, 120}) {
        const std::uint64_t layersBefore = scene.renderer.stats().crossfadeLayers;
        QVERIFY(scene.frame(ms));
        QCOMPARE(scene.renderer.stats().crossfadeLayers - layersBefore, std::uint64_t{1});
        QVERIFY(comp.activeLayoutCrossfadeForView(lowerId) && comp.activeLayoutCrossfadeForView(upperId));
        const RectI below = comp.activeLayoutCrossfadeForView(lowerId)->interpolatedRect();
        const RectI common = below.intersected(comp.activeLayoutCrossfadeForView(upperId)->interpolatedRect());
        const QImage image = scene.picture();
        const QRgb shared = image.pixel(common.x + common.width / 2, common.y + common.height / 2);
        QVERIFY2(difference(shared, both) <= 1.5, described(shared, both).constData());
        const QRgb alone = image.pixel(below.x + 6, below.y + 6);
        QVERIFY2(difference(alone, one) <= 1.5, described(alone, one).constData());
    }
    upper.destroy();
    lower.destroy();
}

/// The pictures mix as light, and not as the values that the monitor gets.
void Phase12EffectsTest::aMorphMixesLightOnAnHdrOutput()
{
    MorphPixels scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
    }
    QVERIFY(scene.init());
    Compositor& comp = scene.comp;
    QVERIFY(comp.setOutputHdr(scene.out, true));
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 160, 120, 0xFF22BB44u));
    const ViewId vid = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(vid, RectI{20, 20, 160, 120}, false));
    QVERIFY(scene.frame(0, true));
    const QRgb after = scene.picture().pixel(100, 80);
    scene.recolor(win, 0xFFCC3344u);
    QVERIFY(scene.frame(0, true));
    const QRgb before = scene.picture().pixel(100, 80);
    scene.animate();
    QVERIFY(comp.setViewGeometry(vid, RectI{200, 140, 240, 200}, false));
    QVERIFY(scene.frame(1));
    scene.recolor(win, 0xFF22BB44u);
    for (const std::uint64_t ms : {20, 40, 70, 100}) {
        QVERIFY(scene.frame(ms));
        const LayoutCrossfadeState* const cf = comp.activeLayoutCrossfadeForView(vid);
        QVERIFY(cf != nullptr);
        const RectI shown = cf->interpolatedRect();
        const auto share = [&](int from, int to) {
            return pqOfLight(std::lerp(lightOfPq(from), lightOfPq(to), static_cast<double>(cf->progress)));
        };
        const Premultiplied expected{share(qRed(before), qRed(after)), share(qGreen(before), qGreen(after)),
                                     share(qBlue(before), qBlue(after)), 255.0};
        const QRgb middle = scene.picture().pixel(shown.x + shown.width / 2, shown.y + shown.height / 2);
        QVERIFY2(difference(middle, expected) <= 2.0, described(middle, expected).constData());
    }
    win.destroy();
}

void Phase12EffectsTest::aMorphKeepsTheRoundCorners_data()
{
    QTest::addColumn<bool>("subsurfaceReachesOut"); // The snapshot is a composite then. Its own corners are square.
    QTest::newRow("one surface") << false;
    QTest::newRow("with a subsurface that reaches out") << true;
}

/// The snapshot is a copy of the client texture, which has square corners.
void Phase12EffectsTest::aMorphKeepsTheRoundCorners()
{
    QFETCH(bool, subsurfaceReachesOut);
    MorphPixels scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
    }
    QVERIFY(scene.init());
    Compositor& comp = scene.comp;
    DecorationStyle style;
    style.enabled = true;
    style.titleBarHeight = 24;
    style.borderWidth = 0;
    style.cornerRadii = {16, 16, 16, 16};
    style.shadowEnabled = false;
    comp.setDecorationStyle(style);
    TestToplevel win;
    win.windowGeometry = RectI{0, 0, 160, 120}; // Without it, the subsurface makes the frame larger.
    QVERIFY(win.map(scene.client, comp, 160, 120, 0xFFCC3344u, /*requestSsd=*/true));
    ColorSurface sub;
    wl_subsurface* subsurface = nullptr;
    if (subsurfaceReachesOut) {
        QVERIFY(sub.create(scene.client));
        subsurface = wl_subcompositor_get_subsurface(scene.client.subcompositor, sub.surface, win.surface);
        wl_subsurface_set_position(subsurface, 0, 80);
        QVERIFY(sub.show(scene.client, 40, 80, 0xFF20E020u));
        scene.recolor(win, 0xFFCC3344u);
    }
    const ViewId vid = comp.views().ids().front();
    const RectI from{20, 60, 160, 120};
    QVERIFY(comp.setViewGeometry(vid, from, false));
    QVERIFY(scene.frame(0, true));
    const auto cornersAreRight = [&](const RectI& content) {
        const QImage image = scene.picture();
        const Premultiplied background = premultiplied(0xFF0000FFu);
        const int y = content.bottom() - 2;
        // The subsurface covers the left corner, and its own corner is square.
        const bool left = subsurfaceReachesOut
            ? difference(image.pixel(content.x + 1, content.bottom() + 38), premultiplied(0xFF20E020u)) <= 1.0
            : difference(image.pixel(content.x + 1, y), background) <= 1.0;
        return left && difference(image.pixel(content.right() - 2, y), background) <= 1.0
            && difference(image.pixel(content.x + content.width / 2, y), premultiplied(0xFFCC3344u)) <= 1.0;
    };
    QVERIFY(cornersAreRight(from));
    scene.animate();
    QVERIFY(comp.setViewGeometry(vid, RectI{200, 140, 240, 200}, false));
    for (const std::uint64_t ms : {1, 20, 60, 120}) {
        QVERIFY(scene.frame(ms));
        const LayoutCrossfadeState* const cf = comp.activeLayoutCrossfadeForView(vid);
        QVERIFY(cf != nullptr);
        QVERIFY(cornersAreRight(cf->liveMap(comp.views().hot(vid)->geometry, RectI{0, 0, 160, 120}).contentTo));
    }
    if (subsurface) {
        wl_subsurface_destroy(subsurface);
        wl_surface_destroy(sub.surface);
        sub.buffer.destroy();
    }
    win.destroy();
}

void Phase12EffectsTest::aMorphOnTwoOutputsIsSolid()
{
    MorphPixels scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
    }
    QVERIFY(scene.init(1.0, /*twoOutputs=*/true));
    Compositor& comp = scene.comp;
    QCOMPARE(comp.outputs().ids().size(), std::size_t{2});
    const OutputId second = comp.outputs().ids().back();
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 160, 120, 0xFFCC3344u));
    const ViewId vid = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(vid, RectI{400, 100, 160, 120}, false));
    QVERIFY(scene.frame(0, true));
    scene.animate();
    QVERIFY(comp.setViewGeometry(vid, RectI{700, 200, 240, 200}, false));
    bool onBoth = false;
    for (const std::uint64_t ms : {5, 15, 25, 35, 50, 80}) {
        QVERIFY(scene.frame(ms));
        QVERIFY(comp.activeLayoutCrossfadeForView(vid) != nullptr);
        const SolidCount first = countSolid(scene.picture(), 0xFFCC3344u);
        const SolidCount next = countSolid(scene.picture(second), 0xFFCC3344u);
        QCOMPARE(first.other, 0);
        QCOMPARE(next.other, 0);
        QVERIFY(first.window + next.window > 10'000);
        QVERIFY(scene.fullRepaintIsTheSame(ms));
        onBoth |= first.window > 0 && next.window > 0;
    }
    QVERIFY(onBoth);
    win.destroy();
}

/// The mix of the two pictures has the depth of the window.
void Phase12EffectsTest::aTiltedMorphStaysBehindANearerWindow()
{
    MorphPixels scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
    }
    QVERIFY(scene.init());
    Compositor& comp = scene.comp;
    TestToplevel nearer;
    TestToplevel farther;
    QVERIFY(nearer.map(scene.client, comp, 160, 120, 0xFF22BB44u, false, WL_SHM_FORMAT_XRGB8888));
    const ViewId nearerId = comp.views().ids().front();
    QVERIFY(farther.map(scene.client, comp, 160, 120, 0xFFCC3344u, false, WL_SHM_FORMAT_XRGB8888));
    ViewId fartherId;
    for (const ViewId id : comp.views().ids()) {
        fartherId = id != nearerId ? id : fartherId;
    }
    QVERIFY(comp.setViewGeometry(nearerId, RectI{200, 150, 160, 120}, false));
    QVERIFY(comp.setViewGeometry(fartherId, RectI{140, 110, 160, 120}, false));
    for (const ViewId id : {nearerId, fartherId}) {
        Transform3DState tr;
        tr.view = id;
        tr.active = true;
        tr.rotateXDeg = 5.0f;
        tr.translateZ = id == fartherId ? -200.0f : 0.0f;
        comp.setViewTransform3D(id, tr);
    }
    QVERIFY(scene.frame(0, true));
    // The farther window is higher in the stack, and the depth hides it here.
    QCOMPARE(scene.picture().pixel(280, 210), qRgb(0x22, 0xBB, 0x44));
    scene.animate();
    QVERIFY(comp.setViewGeometry(fartherId, RectI{120, 100, 200, 160}, false));
    for (const std::uint64_t ms : {1, 40, 90}) {
        QVERIFY(scene.frame(ms));
        QVERIFY(comp.activeLayoutCrossfadeForView(fartherId) != nullptr);
        const QImage image = scene.picture();
        QCOMPARE(image.pixel(280, 210), qRgb(0x22, 0xBB, 0x44));
        QCOMPARE(image.pixel(180, 180), qRgb(0xCC, 0x33, 0x44));
    }
    farther.destroy();
    nearer.destroy();
}

void Phase12EffectsTest::aTiltedMorphHidesAFartherWindowAboveIt_data()
{
    QTest::addColumn<int>("corner");
    QTest::newRow("square corners") << 0;
    QTest::newRow("round corners") << 30;
}

/// The window below in the stack is nearer, so the other one is behind it, at rest and in a morph.
void Phase12EffectsTest::aTiltedMorphHidesAFartherWindowAboveIt()
{
    QFETCH(const int, corner);
    MorphPixels scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
    }
    QVERIFY(scene.init());
    Compositor& comp = scene.comp;
    TestToplevel nearer;
    TestToplevel farther;
    QVERIFY(nearer.map(scene.client, comp, 160, 120, 0xFF22BB44u, false, WL_SHM_FORMAT_XRGB8888));
    const ViewId nearerId = comp.views().ids().front();
    QVERIFY(farther.map(scene.client, comp, 160, 120, 0xFFCC3344u, false, WL_SHM_FORMAT_XRGB8888));
    ViewId fartherId;
    for (const ViewId id : comp.views().ids()) {
        fartherId = id != nearerId ? id : fartherId;
    }
    QVERIFY(comp.setViewGeometry(nearerId, RectI{200, 150, 160, 120}, false));
    QVERIFY(comp.setViewGeometry(fartherId, RectI{140, 110, 160, 120}, false));
    for (const ViewId id : {nearerId, fartherId}) {
        const auto radius = static_cast<std::uint16_t>(corner);
        comp.scene().setCornerRadii(comp.surfaces().hot(comp.views().hot(id)->surface)->contentNode,
                                    {radius, radius, radius, radius});
        Transform3DState tr;
        tr.view = id;
        tr.active = true;
        tr.rotateXDeg = 5.0f;
        tr.translateZ = id == fartherId ? -200.0f : 0.0f;
        comp.setViewTransform3D(id, tr);
    }
    QVERIFY(scene.frame(0, true));
    QCOMPARE(scene.picture().pixel(260, 190), qRgb(0x22, 0xBB, 0x44));
    QCOMPARE(scene.picture().pixel(180, 160), qRgb(0xCC, 0x33, 0x44));
    // A round corner hides nothing.
    QCOMPARE(scene.picture().pixel(204, 154), corner > 0 ? qRgb(0xCC, 0x33, 0x44) : qRgb(0x22, 0xBB, 0x44));
    scene.animate();
    QVERIFY(comp.setViewGeometry(nearerId, RectI{190, 140, 200, 160}, false));
    for (const std::uint64_t ms : {1, 40, 90}) {
        QVERIFY(scene.frame(ms));
        QVERIFY(comp.activeLayoutCrossfadeForView(nearerId) != nullptr);
        const QImage image = scene.picture();
        QCOMPARE(image.pixel(260, 190), qRgb(0x22, 0xBB, 0x44));
        QCOMPARE(image.pixel(170, 150), qRgb(0xCC, 0x33, 0x44));
    }
    farther.destroy();
    nearer.destroy();
}

void Phase12EffectsTest::aTiltedWindowWithOtherColorsIsTilted_data()
{
    QTest::addColumn<bool>("hdr");
    QTest::addColumn<bool>("isP3");
    QTest::addColumn<bool>("isSrgbWindow");
    QTest::newRow("sdr output") << false << false << false;
    QTest::newRow("hdr output") << true << false << false;
    QTest::newRow("hdr output with display p3") << true << true << false;
    QTest::newRow("srgb window on an hdr output") << true << false << true;
    QTest::newRow("srgb window on an hdr output with display p3") << true << true << true;
}

/// The shader that converts the colors does not tilt, so the renderer does the two things one after the other. An sRGB
/// window needs only the shader that tilts, which takes the primaries of the output.
void Phase12EffectsTest::aTiltedWindowWithOtherColorsIsTilted()
{
    QFETCH(const bool, hdr);
    QFETCH(const bool, isP3);
    QFETCH(const bool, isSrgbWindow);
    MorphPixels scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
    }
    QVERIFY(scene.init());
    Compositor& comp = scene.comp;
    QVERIFY(comp.setOutputHdr(scene.out, hdr));
    if (isP3) {
        ColorImageDescription& color = comp.outputs().hot(scene.out)->colorDescription;
        color.primaries = ColorPrimaries::DisplayP3;
        color.primariesCoords = namedPrimariesCoords(ColorPrimaries::DisplayP3);
    }
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 300, 200, 0xFFB09060u));
    const ViewId vid = comp.views().ids().front();
    SurfaceHot* const sh = comp.surfaces().hot(comp.views().hot(vid)->surface);
    sh->committed.hasColorDescription = !isSrgbWindow;
    sh->committed.colorDescription = makeHdrPqImageDescription(1000.0f, 400.0f, 0.005f, 203.0f);
    QVERIFY(comp.setViewGeometry(vid, RectI{170, 140, 300, 200}, false));
    QVERIFY(scene.frame(0, true));
    const QRgb flat = scene.picture().pixel(320, 240);
    const QRgb background = scene.picture().pixel(20, 20);
    QCOMPARE(scene.picture().pixel(180, 240), flat);
    Transform3DState tr;
    tr.view = vid;
    tr.active = true;
    tr.rotateYDeg = 60.0f;
    comp.setViewTransform3D(vid, tr);
    QVERIFY(scene.frame(0, true));
    const QImage image = scene.picture();
    QVERIFY2(difference(image.pixel(320, 240),
                        Premultiplied{double(qRed(flat)), double(qGreen(flat)), double(qBlue(flat)), 255.0})
                 <= 1.0,
             qPrintable(QString::number(image.pixel(320, 240), 16)));
    QCOMPARE(image.pixel(180, 240), background);
    QCOMPARE(image.pixel(460, 240), background);
    win.destroy();
}

/// A window can have colors above its alpha, which add light. The division by the alpha must not make a highlight of
/// it.
void Phase12EffectsTest::aTiltedWindowWithLightAboveItsAlphaIsNotBrighter()
{
    MorphPixels scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
    }
    QVERIFY(scene.init());
    Compositor& comp = scene.comp;
    QVERIFY(comp.setOutputHdr(scene.out, true));
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 300, 200, 0x01191919u));
    const ViewId vid = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(vid, RectI{170, 140, 300, 200}, false));
    QVERIFY(scene.frame(0, true));
    const QRgb flat = scene.picture().pixel(320, 240);
    Transform3DState tr;
    tr.view = vid;
    tr.active = true;
    tr.rotateYDeg = 60.0f;
    comp.setViewTransform3D(vid, tr);
    QVERIFY(scene.frame(0, true));
    const QRgb tilted = scene.picture().pixel(320, 240);
    QVERIFY2(difference(tilted, Premultiplied{double(qRed(flat)), double(qGreen(flat)), double(qBlue(flat)), 255.0})
                 <= 1.0,
             qPrintable(QStringLiteral("tilted %1, flat %2").arg(tilted, 0, 16).arg(flat, 0, 16)));
    win.destroy();
}

void Phase12EffectsTest::aMorphKeepsTheHighlightsOnAnHdrOutput_data()
{
    QTest::addColumn<bool>("withSubsurface");
    QTest::addColumn<bool>("isTilted");
    QTest::addColumn<bool>("isSeeThrough");
    QTest::addColumn<bool>("isOnSdrOutput"); // The window belongs to an SDR output and reaches into an HDR one.
    QTest::newRow("one surface") << false << false << false << false;
    QTest::newRow("with a subsurface") << true << false << false << false;
    QTest::newRow("tilted") << false << true << false << false;
    QTest::newRow("see-through") << false << false << true << false;
    QTest::newRow("from an sdr output") << false << false << false << true;
}

/// The old picture has colors that are brighter than sRGB white, and outside of the sRGB primaries.
void Phase12EffectsTest::aMorphKeepsTheHighlightsOnAnHdrOutput()
{
    QFETCH(const bool, withSubsurface);
    QFETCH(const bool, isTilted);
    QFETCH(const bool, isSeeThrough);
    QFETCH(const bool, isOnSdrOutput);
    MorphPixels scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
    }
    QVERIFY(scene.init(1.0, /*twoOutputs=*/isOnSdrOutput));
    Compositor& comp = scene.comp;
    const OutputId hdrOutput = comp.outputs().ids().back();
    QVERIFY(comp.setOutputHdr(hdrOutput, true));
    const int shift = isOnSdrOutput ? 400 : 0;
    const std::uint32_t color = isSeeThrough ? 0x80205C18u : 0xFF40B830u; // In PQ, the green is about 700 nits.
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 240, 200, color));
    ColorSurface sub;
    wl_subsurface* subsurface = nullptr;
    if (withSubsurface) {
        QVERIFY(sub.create(scene.client));
        subsurface = wl_subcompositor_get_subsurface(scene.client.subcompositor, sub.surface, win.surface);
        wl_subsurface_set_position(subsurface, 60, 40);
        QVERIFY(sub.show(scene.client, 100, 80, color));
        scene.recolor(win, color);
    }
    for (const SurfaceId id : comp.surfaces().ids()) {
        comp.surfaces().hot(id)->committed.hasColorDescription = true;
        comp.surfaces().hot(id)->committed.colorDescription =
            makeHdrPqImageDescription(1000.0f, 400.0f, 0.005f, 203.0f);
    }
    const ViewId vid = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(vid, RectI{80 + shift, 80, 240, 200}, false));
    if (isTilted) {
        Transform3DState tr;
        tr.view = vid;
        tr.active = true;
        tr.rotateXDeg = 5.0f;
        comp.setViewTransform3D(vid, tr);
    }
    QVERIFY(comp.views().hot(vid)->output == scene.out);
    QVERIFY(scene.frame(0, true));
    const QRgb rest = scene.picture(hdrOutput).pixel(isOnSdrOutput ? 40 : 200, 180);
    const Premultiplied expected{double(qRed(rest)), double(qGreen(rest)), double(qBlue(rest)), 255.0};
    scene.animate();
    QVERIFY(comp.setViewGeometry(vid, RectI{100 + shift, 90, 300, 260}, false));
    for (const std::uint64_t ms : {1, 30, 60, 90}) {
        QVERIFY(scene.frame(ms));
        QVERIFY(comp.activeLayoutCrossfadeForView(vid) != nullptr);
        const QImage image = scene.picture(hdrOutput);
        const int left = isOnSdrOutput ? 240 : 0;
        for (QPoint at : {QPoint(250, 150), QPoint(260, 180), QPoint(300, 220)}) {
            at.rx() -= left;
            QVERIFY2(difference(image.pixel(at), expected) <= 1.0, described(image.pixel(at), expected).constData());
        }
    }
    if (subsurface) {
        wl_subsurface_destroy(subsurface);
        wl_surface_destroy(sub.surface);
        sub.buffer.destroy();
    }
    win.destroy();
}

void Phase12EffectsTest::twoWobblingWindowsFollowTheOutputOfEachOther_data()
{
    QTest::addColumn<bool>("isCircle");
    QTest::newRow("each follows the other") << true;
    QTest::newRow("one follows the other") << false;
}

/// Each window has its main surface on one output and a subsurface on the other. No order of the outputs is right for
/// both when a shader starts or stops to draw them. With one such window there is a right order, and each output has
/// one plan.
void Phase12EffectsTest::twoWobblingWindowsFollowTheOutputOfEachOther()
{
    QFETCH(const bool, isCircle);
    MorphPixels scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
    }
    QVERIFY(scene.init(1.0, /*twoOutputs=*/true));
    Compositor& comp = scene.comp;
    struct Window
    {
        TestToplevel top;
        ColorSurface sub;
        wl_subsurface* subsurface = nullptr;
        ViewId view;
        RectI place;
        int subX = 0;
    };
    std::array<Window, 2> windows;
    windows[0].place = RectI{420, 20, 200, 120};
    windows[0].subX = isCircle ? 160 : 40;
    windows[1].place = RectI{660, 240, 200, 120};
    windows[1].subX = -60;
    struct Shader
    {
        std::array<SurfaceId, 2> surfaces;
        bool draws = false;
        int plans = 0;
    } shader;
    for (std::size_t w = 0; w < windows.size(); ++w) {
        Window& win = windows[w];
        win.top.windowGeometry = RectI{0, 0, 200, 120};
        QVERIFY(win.top.map(scene.client, comp, 200, 120, 0xFFCC3344u));
        for (const ViewId id : comp.views().ids()) {
            win.view = w == 0 || id != windows[0].view ? id : win.view;
        }
        QVERIFY(win.sub.create(scene.client));
        win.subsurface = wl_subcompositor_get_subsurface(scene.client.subcompositor, win.sub.surface, win.top.surface);
        wl_subsurface_set_position(win.subsurface, win.subX, 30);
        QVERIFY(win.sub.show(scene.client, 100, 60, 0xFF20E020u));
        scene.recolor(win.top, 0xFFCC3344u);
        QVERIFY(comp.setViewGeometry(win.view, win.place, false));
        shader.surfaces[w] = comp.views().hot(win.view)->surface;
    }
    QVERIFY(scene.frame(0, true));
    const std::uint64_t stage = scene.renderer.addPassStage(
        PassStageKind::SurfaceDecoration,
        [](void* data, const Compositor&, FramePlan&, OutputFramePlan& plan) {
            Shader& self = *static_cast<Shader*>(data);
            ++self.plans;
            std::erase_if(plan.draws, [&](const QuadDrawItem& draw) {
                return self.draws && draw.surface.isValid() && std::ranges::contains(self.surfaces, draw.surface);
            });
        },
        &shader);
    scene.animate();
    EffectsConfig fx = comp.effectsConfig();
    fx.wobblyEnabled = true;
    comp.setEffectsConfig(fx);
    std::uint32_t time = 10;
    std::uint64_t ms = 8;
    for (const Window& win : windows) {
        const double x = win.place.x + 100.0;
        const double y = win.place.y + 10.0;
        comp.injectPointerMotionAbsolute(time++, x, y);
        QVERIFY(comp.beginInteractiveMove(win.view, BTN_LEFT));
        comp.injectPointerMotionAbsolute(time++, x, y + 90.0);
        QVERIFY(scene.frame(ms));
        ms += 8;
        comp.endInteractiveGrab(false);
    }
    for (int step = 0; step < 6; ++step, ms += 8) {
        shader.draws = !shader.draws;
        shader.plans = 0;
        QVERIFY(scene.frame(ms));
        QCOMPARE(shader.plans, isCircle ? 6 : 4); // Each output plans again, because the shader changed the mesh.
        for (const Window& win : windows) {
            QVERIFY(comp.activeWobblyForView(win.view) != nullptr);
            QCOMPARE(std::popcount(comp.activeWobblyForView(win.view)->mainOutputs), 1);
        }
        // A second frame at the same time has all reports, so it is what the first one has to show.
        QVERIFY2(scene.fullRepaintIsTheSame(ms), qPrintable(QString::number(step)));
    }
    QVERIFY(scene.renderer.removePassStage(stage));
    for (Window& win : windows) {
        wl_subsurface_destroy(win.subsurface);
        wl_surface_destroy(win.sub.surface);
        win.sub.buffer.destroy();
        win.top.destroy();
    }
}

void Phase12EffectsTest::aTiltedWindowHidesOnlyWhatItsKindHides_data()
{
    const std::uint32_t solid = 0xFF22BB44u;
    const std::uint32_t seeThrough = 0x80115D22u;
    const std::uint32_t argb = WL_SHM_FORMAT_ARGB8888;
    const std::uint32_t xrgb = WL_SHM_FORMAT_XRGB8888;
    const QRect child(30, 20, 120, 50);
    const QList<QRect> allButTheCorners{QRect(12, 0, 136, 120), QRect(0, 12, 160, 96)};
    QTest::addColumn<std::uint32_t>("color");
    QTest::addColumn<QList<QRect>>("opaqueRegion");
    QTest::addColumn<QRect>("childRect");
    QTest::addColumn<std::uint32_t>("childFormat");
    QTest::addColumn<bool>("hasWindowGeometry");
    QTest::addColumn<bool>("isSolid");
    QTest::newRow("opaque region without the corners") << solid << allButTheCorners << child << argb << true << true;
    QTest::newRow("no window geometry") << solid << allButTheCorners << child << argb << false << true;
    QTest::newRow("see-through") << seeThrough << QList<QRect>{} << child << argb << true << false;
    QTest::newRow("see-through with an opaque child") << seeThrough << QList<QRect>{} << child << xrgb << true << false;
    QTest::newRow("see-through below an opaque child")
        << seeThrough << QList<QRect>{} << QRect(0, 0, 160, 120) << xrgb << true << true;
    QTest::newRow("see-through with an opaque strip")
        << seeThrough << QList<QRect>{QRect(0, 0, 160, 40), QRect(0, 10, 160, 40)} << child << argb << true << false;
}

/// The window below in the stack is nearer and has a solid child. The child never shows through the other window alone.
void Phase12EffectsTest::aTiltedWindowHidesOnlyWhatItsKindHides()
{
    QFETCH(const std::uint32_t, color);
    QFETCH(const QList<QRect>, opaqueRegion);
    QFETCH(const QRect, childRect);
    QFETCH(const std::uint32_t, childFormat);
    QFETCH(const bool, hasWindowGeometry);
    QFETCH(const bool, isSolid);
    MorphPixels scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
    }
    QVERIFY(scene.init());
    Compositor& comp = scene.comp;
    TestToplevel nearer;
    TestToplevel farther;
    QVERIFY(nearer.map(scene.client, comp, 160, 120, color));
    const ViewId nearerId = comp.views().ids().front();
    ColorSurface child;
    QVERIFY(child.create(scene.client));
    wl_subsurface* const subsurface =
        wl_subcompositor_get_subsurface(scene.client.subcompositor, child.surface, nearer.surface);
    wl_subsurface_set_position(subsurface, childRect.x(), childRect.y());
    QVERIFY(child.show(scene.client, childRect.width(), childRect.height(), 0xFFE0C020u, childFormat));
    if (!opaqueRegion.isEmpty()) {
        wl_region* const region = wl_compositor_create_region(scene.client.compositor);
        for (const QRect& rect : opaqueRegion) {
            wl_region_add(region, rect.x(), rect.y(), rect.width(), rect.height());
        }
        wl_surface_set_opaque_region(nearer.surface, region);
        wl_region_destroy(region);
    }
    scene.recolor(nearer, color);
    QVERIFY(farther.map(scene.client, comp, 160, 120, 0xFFCC3344u, false, WL_SHM_FORMAT_XRGB8888));
    ViewId fartherId;
    for (const ViewId id : comp.views().ids()) {
        fartherId = id != nearerId ? id : fartherId;
    }
    QVERIFY(comp.setViewGeometry(nearerId, RectI{200, 150, 160, 120}, false));
    QVERIFY(comp.setViewGeometry(fartherId, RectI{140, 110, 160, 120}, false));
    for (const ViewId id : {nearerId, fartherId}) {
        Transform3DState tr;
        tr.view = id;
        tr.active = true;
        tr.rotateXDeg = 5.0f;
        tr.translateZ = id == fartherId ? -200.0f : 0.0f;
        comp.setViewTransform3D(id, tr);
    }
    if (!hasWindowGeometry) { // As an X11 window
        const XdgToplevelId toplevel = comp.views().hot(nearerId)->toplevel;
        comp.xdgSurfaces().hot(comp.xdgToplevels().hot(toplevel)->xdgSurface)->effectiveGeometry = RectI{};
    }
    const QRgb red = qRgb(0xCC, 0x33, 0x44);
    const QRgb yellow = qRgb(0xE0, 0xC0, 0x20);
    const auto check = [&] {
        const QImage image = scene.picture();
        QCOMPARE(image.pixel(260, 190), isSolid ? yellow : red);
        QCOMPARE(image.pixel(214, 190), isSolid ? (childRect.x() == 0 ? yellow : QRgb(color)) : red);
        QCOMPARE(image.pixel(335, 190), yellow); // The child is in the plane of its window, and in front of it.
        QCOMPARE(image.pixel(180, 160), red);
    };
    QVERIFY(scene.frame(0, true));
    check();
    scene.animate();
    QVERIFY(comp.setViewGeometry(nearerId, RectI{200, 150, 170, 128}, false));
    for (const std::uint64_t ms : {1, 40, 90}) {
        QVERIFY(scene.frame(ms));
        QVERIFY(comp.activeLayoutCrossfadeForView(nearerId) != nullptr);
        check();
    }
    farther.destroy();
    wl_subsurface_destroy(subsurface);
    wl_surface_destroy(child.surface);
    child.buffer.destroy();
    nearer.destroy();
}

void Phase12EffectsTest::aTiltedLateWindowHidesAFartherOne_data()
{
    QTest::addColumn<int>("margin");
    QTest::addColumn<std::uint32_t>("format");
    QTest::newRow("opaque format") << 0 << std::uint32_t(WL_SHM_FORMAT_XRGB8888);
    QTest::newRow("opaque region in a shadow") << 60 << std::uint32_t(WL_SHM_FORMAT_ARGB8888);
}

/// A client did not answer a smaller size yet. Only a small part of its old content shows, and that part is solid.
void Phase12EffectsTest::aTiltedLateWindowHidesAFartherOne()
{
    QFETCH(const int, margin);
    QFETCH(const std::uint32_t, format);
    MorphPixels scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
    }
    QVERIFY(scene.init());
    Compositor& comp = scene.comp;
    TestToplevel nearer;
    TestToplevel farther;
    nearer.windowGeometry = RectI{margin, margin, 300, 240};
    QVERIFY(nearer.map(scene.client, comp, 300 + 2 * margin, 240 + 2 * margin, 0xFF22BB44u, false, format));
    const ViewId nearerId = comp.views().ids().front();
    if (margin > 0) {
        wl_region* const region = wl_compositor_create_region(scene.client.compositor);
        wl_region_add(region, margin, margin, 300, 240);
        wl_surface_set_opaque_region(nearer.surface, region);
        wl_region_destroy(region);
        scene.recolor(nearer, 0xFF22BB44u);
    }
    QVERIFY(farther.map(scene.client, comp, 160, 120, 0xFFCC3344u, false, WL_SHM_FORMAT_XRGB8888));
    ViewId fartherId;
    for (const ViewId id : comp.views().ids()) {
        fartherId = id != nearerId ? id : fartherId;
    }
    QVERIFY(comp.setViewGeometry(nearerId, RectI{200, 150, 300, 240}, false));
    comp.cropViewUntilLayoutCompletes(nearerId);
    QVERIFY(comp.setViewGeometry(nearerId, RectI{200, 150, 120, 100}, false));
    comp.cropViewUntilLayoutCompletes(nearerId);
    QVERIFY(comp.setViewGeometry(fartherId, RectI{140, 110, 160, 120}, false));
    for (const ViewId id : {nearerId, fartherId}) {
        Transform3DState tr;
        tr.view = id;
        tr.active = true;
        tr.rotateXDeg = 5.0f;
        tr.translateZ = id == fartherId ? -200.0f : 0.0f;
        comp.setViewTransform3D(id, tr);
    }
    QVERIFY(scene.frame(0, true));
    const QImage image = scene.picture();
    QCOMPARE(image.pixel(250, 190), qRgb(0x22, 0xBB, 0x44));
    QCOMPARE(image.pixel(180, 160), qRgb(0xCC, 0x33, 0x44));
    QCOMPARE(image.pixel(360, 200), qRgb(0x00, 0x00, 0xFF)); // The crop is in use.
    farther.destroy();
    nearer.destroy();
}

/// A solid window has a see-through part that reaches out of it. A farther window above it in the stack covers the
/// part.
void Phase12EffectsTest::aSeeThroughPartOfATiltedSolidWindowHidesNothing()
{
    MorphPixels scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
    }
    QVERIFY(scene.init());
    Compositor& comp = scene.comp;
    TestToplevel nearer;
    TestToplevel farther;
    nearer.windowGeometry = RectI{0, 0, 160, 120};
    QVERIFY(nearer.map(scene.client, comp, 160, 120, 0xFF22BB44u, false, WL_SHM_FORMAT_XRGB8888));
    const ViewId nearerId = comp.views().ids().front();
    ColorSurface child;
    QVERIFY(child.create(scene.client));
    wl_subsurface* const subsurface =
        wl_subcompositor_get_subsurface(scene.client.subcompositor, child.surface, nearer.surface);
    wl_subsurface_set_position(subsurface, -50, 20);
    QVERIFY(child.show(scene.client, 50, 50, 0x80706010u));
    scene.recolor(nearer, 0xFF22BB44u);
    QVERIFY(farther.map(scene.client, comp, 160, 120, 0xFFCC3344u, false, WL_SHM_FORMAT_XRGB8888));
    ViewId fartherId;
    for (const ViewId id : comp.views().ids()) {
        fartherId = id != nearerId ? id : fartherId;
    }
    QVERIFY(comp.setViewGeometry(nearerId, RectI{200, 150, 160, 120}, false));
    QVERIFY(comp.setViewGeometry(fartherId, RectI{140, 110, 160, 120}, false));
    for (const ViewId id : {nearerId, fartherId}) {
        Transform3DState tr;
        tr.view = id;
        tr.active = true;
        tr.rotateXDeg = 5.0f;
        tr.translateZ = id == fartherId ? -200.0f : 0.0f;
        comp.setViewTransform3D(id, tr);
    }
    QVERIFY(scene.frame(0, true));
    const QImage image = scene.picture();
    QCOMPARE(image.pixel(175, 190), qRgb(0xCC, 0x33, 0x44));
    QCOMPARE(image.pixel(260, 190), qRgb(0x22, 0xBB, 0x44));
    farther.destroy();
    wl_subsurface_destroy(subsurface);
    wl_surface_destroy(child.surface);
    child.buffer.destroy();
    nearer.destroy();
}

/// Only the title bar of a shaded window shows, and it is solid.
void Phase12EffectsTest::aTiltedShadedWindowHidesAFartherOne()
{
    MorphPixels scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
    }
    QVERIFY(scene.init());
    Compositor& comp = scene.comp;
    DecorationStyle style = comp.decorationStyle();
    style.enabled = true;
    style.titleBarHeight = 40;
    style.activeTitleColor = {0.0f, 1.0f, 0.0f, 1.0f};
    style.inactiveTitleColor = {0.0f, 1.0f, 0.0f, 1.0f};
    comp.setDecorationStyle(style);
    TestToplevel nearer;
    TestToplevel farther;
    QVERIFY(nearer.map(scene.client, comp, 160, 120, 0xFF22BB44u, false, WL_SHM_FORMAT_XRGB8888));
    const ViewId nearerId = comp.views().ids().front();
    comp.setViewServerDecorations(nearerId, true);
    QVERIFY(farther.map(scene.client, comp, 160, 120, 0xFFCC3344u, false, WL_SHM_FORMAT_XRGB8888));
    ViewId fartherId;
    for (const ViewId id : comp.views().ids()) {
        fartherId = id != nearerId ? id : fartherId;
    }
    comp.setViewServerDecorations(fartherId, false);
    QVERIFY(comp.setViewGeometry(nearerId, RectI{200, 190, 160, 120}, false));
    QVERIFY(comp.setViewGeometry(fartherId, RectI{140, 110, 160, 120}, false));
    comp.setViewShaded(nearerId, true);
    for (const ViewId id : {nearerId, fartherId}) {
        Transform3DState tr;
        tr.view = id;
        tr.active = true;
        tr.translateZ = id == fartherId ? -200.0f : 0.0f;
        tr.rotateXDeg = 5.0f;
        comp.setViewTransform3D(id, tr);
    }
    QVERIFY(scene.frame(0, true));
    const QImage image = scene.picture();
    for (int x = 215; x < 285; ++x) { // The title is in the bar too.
        QVERIFY2(image.pixel(x, 180) != qRgb(0xCC, 0x33, 0x44), qPrintable(QString::number(x)));
    }
    QCOMPARE(image.pixel(180, 160), qRgb(0xCC, 0x33, 0x44));
    farther.destroy();
    nearer.destroy();
}

/// The window has a shadow of its own and a solid side bar. The crop moves the corner of what shows, but not the bar.
void Phase12EffectsTest::aCroppedWindowShowsWhatIsBehindItsSeeThroughPart()
{
    MorphPixels scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
    }
    QVERIFY(scene.init());
    Compositor& comp = scene.comp;
    TestToplevel behind;
    TestToplevel window;
    QVERIFY(behind.map(scene.client, comp, 40, 40, 0xFFCC3344u, false, WL_SHM_FORMAT_XRGB8888));
    const ViewId behindId = comp.views().ids().front();
    window.windowGeometry = RectI{60, 60, 300, 240};
    const std::uint32_t color = 0x80115D22u;
    QVERIFY(window.map(scene.client, comp, 420, 360, color));
    wl_region* const region = wl_compositor_create_region(scene.client.compositor);
    wl_region_add(region, 60, 60, 70, 240);
    wl_surface_set_opaque_region(window.surface, region);
    wl_region_destroy(region);
    scene.recolor(window, color);
    ViewId windowId;
    for (const ViewId id : comp.views().ids()) {
        windowId = id != behindId ? id : windowId;
    }
    QVERIFY(comp.setViewGeometry(behindId, RectI{180, 180, 40, 40}, false));
    QVERIFY(comp.setViewGeometry(windowId, RectI{100, 100, 200, 160}, false));
    comp.cropViewUntilLayoutCompletes(windowId);
    QVERIFY(scene.frame(0, true));
    const QImage image = scene.picture();
    const Premultiplied expected = over(premultiplied(color), premultiplied(0xFFCC3344u));
    QVERIFY2(difference(image.pixel(200, 200), expected) <= 1.0,
             described(image.pixel(200, 200), expected).constData());
    window.destroy();
    behind.destroy();
}

/// The old picture is gone after the path, and the morph still glides. Only the child has other colors.
void Phase12EffectsTest::aTiltedChildWithOtherColorsIsTiltedInAGlide()
{
    MorphPixels scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
    }
    QVERIFY(scene.init());
    Compositor& comp = scene.comp;
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 300, 200, 0xFFCC3344u));
    const ViewId vid = comp.views().ids().front();
    ColorSurface child;
    QVERIFY(child.create(scene.client));
    wl_subsurface* const subsurface =
        wl_subcompositor_get_subsurface(scene.client.subcompositor, child.surface, win.surface);
    wl_subsurface_set_position(subsurface, 0, 40);
    QVERIFY(child.show(scene.client, 100, 120, 0xFF70B060u));
    scene.recolor(win, 0xFFCC3344u);
    for (const SurfaceId id : comp.surfaces().ids()) {
        if (id != comp.views().hot(vid)->surface) {
            CommittedSurfaceHot& committed = comp.surfaces().hot(id)->committed;
            committed.hasColorDescription = true;
            committed.colorDescription = makeHdrPqImageDescription(1000.0f, 400.0f, 0.005f, 203.0f);
        }
    }
    QVERIFY(comp.setViewGeometry(vid, RectI{170, 140, 300, 200}, false));
    Transform3DState tr;
    tr.view = vid;
    tr.active = true;
    tr.rotateYDeg = 60.0f;
    comp.setViewTransform3D(vid, tr);
    QVERIFY(scene.frame(0, true));
    scene.animate();
    QVERIFY(comp.setViewGeometry(vid, RectI{150, 120, 340, 240}, false));
    QVERIFY(scene.frame(60));
    QVERIFY(comp.setViewGeometry(vid, RectI{130, 100, 380, 280}, false));
    QVERIFY(scene.frame(61));
    QVERIFY(scene.frame(210));
    const LayoutCrossfadeState* const cf = comp.activeLayoutCrossfadeForView(vid);
    QVERIFY(cf != nullptr);
    QVERIFY(cf->pathDone && cf->gliding);
    const QImage image = scene.picture();
    const int flatLeft = cf->interpolatedRect().x;
    int childPixels = 0;
    for (int x = 0; x < image.width(); ++x) {
        const QRgb pixel = image.pixel(x, 240);
        const bool isBackground = difference(pixel, premultiplied(0xFF0000FFu)) <= 1.0;
        QVERIFY2(isBackground || x > flatLeft + 40, qPrintable(QString::number(x)));
        childPixels += !isBackground && difference(pixel, premultiplied(0xFFCC3344u)) > 1.0 ? 1 : 0;
    }
    QCOMPARE(image.pixel(330, 240), qRgb(0xCC, 0x33, 0x44));
    QCOMPARE_GT(childPixels, 20);
    wl_subsurface_destroy(subsurface);
    wl_surface_destroy(child.surface);
    child.buffer.destroy();
    win.destroy();
}

void Phase12EffectsTest::aMorphHasTheColorsOfEachHdrOutput_data()
{
    QTest::addColumn<std::array<float, 2>>("sdrNits");
    QTest::addColumn<std::array<float, 2>>("peakNits");
    QTest::addColumn<bool>("isAbsolute"); // The light of the content does not follow the SDR brightness.
    using Pair = std::array<float, 2>;
    QTest::newRow("other SDR brightness") << Pair{203.0f, 400.0f} << Pair{1000.0f, 1000.0f} << false;
    QTest::newRow("other SDR brightness, absolute") << Pair{203.0f, 400.0f} << Pair{1000.0f, 1000.0f} << true;
    QTest::newRow("lower peak") << Pair{203.0f, 203.0f} << Pair{1000.0f, 400.0f} << false;
    QTest::newRow("higher peak") << Pair{203.0f, 203.0f} << Pair{400.0f, 1000.0f} << false;
}

/// A window on two HDR outputs. The outputs show its highlights in different ways, also in the old picture.
void Phase12EffectsTest::aMorphHasTheColorsOfEachHdrOutput()
{
    using Pair = std::array<float, 2>;
    QFETCH(const Pair, sdrNits);
    QFETCH(const Pair, peakNits);
    QFETCH(const bool, isAbsolute);
    MorphPixels scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
    }
    QVERIFY(scene.init(1.0, /*twoOutputs=*/true));
    Compositor& comp = scene.comp;
    const std::array<OutputId, 2> outputs{outputAt(comp, 0, 0), outputAt(comp, 640, 0)};
    for (std::size_t o = 0; o < outputs.size(); ++o) {
        comp.outputs().hot(outputs[o])->hdrMaxLuminanceNits = peakNits[o];
        QVERIFY(comp.setOutputHdr(outputs[o], true));
        QVERIFY(comp.setOutputSdrBrightness(outputs[o], sdrNits[o]));
    }
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 240, 200, 0xFF40B830u));
    const ViewId vid = comp.views().ids().front();
    CommittedSurfaceHot& committed = comp.surfaces().hot(comp.views().hot(vid)->surface)->committed;
    committed.hasColorDescription = true;
    committed.colorDescription = makeHdrPqImageDescription(1000.0f, 400.0f, 0.005f, 203.0f);
    committed.colorDescription.isWindowsBt2100 = isAbsolute;
    QVERIFY(comp.setViewGeometry(vid, RectI{520, 80, 240, 200}, false));
    QVERIFY(scene.frame(0, true));
    const std::array<QPoint, 2> places{QPoint(600, 180), QPoint(40, 180)};
    std::array<Premultiplied, 2> expected{};
    for (std::size_t o = 0; o < outputs.size(); ++o) {
        const QRgb rest = scene.picture(outputs[o]).pixel(places[o]);
        expected[o] = {double(qRed(rest)), double(qGreen(rest)), double(qBlue(rest)), 255.0};
    }
    QVERIFY(isAbsolute || std::abs(expected[0][1] - expected[1][1]) > 4.0);
    scene.animate();
    QVERIFY(comp.setViewGeometry(vid, RectI{500, 70, 300, 260}, false));
    for (const std::uint64_t ms : {1, 30, 60, 90}) {
        QVERIFY(scene.frame(ms));
        QVERIFY(comp.activeLayoutCrossfadeForView(vid) != nullptr);
        for (std::size_t o = 0; o < outputs.size(); ++o) {
            const QRgb shown = scene.picture(outputs[o]).pixel(places[o]);
            QVERIFY2(difference(shown, expected[o]) <= 1.0, described(shown, expected[o]).constData());
        }
    }
    win.destroy();
}

/// The old picture has the colors of the output at the start of the morph. Then a user changes the SDR brightness.
void Phase12EffectsTest::aMorphFollowsTheBrightnessOfTheOutput()
{
    MorphPixels scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
    }
    QVERIFY(scene.init());
    Compositor& comp = scene.comp;
    QVERIFY(comp.setOutputHdr(scene.out, true));
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 240, 200, 0xFF40B830u));
    const ViewId vid = comp.views().ids().front();
    CommittedSurfaceHot& committed = comp.surfaces().hot(comp.views().hot(vid)->surface)->committed;
    committed.hasColorDescription = true;
    committed.colorDescription = makeHdrPqImageDescription(1000.0f, 400.0f, 0.005f, 203.0f);
    QVERIFY(comp.setViewGeometry(vid, RectI{80, 80, 240, 200}, false));
    std::array<Premultiplied, 2> expected{};
    for (const int i : {1, 0}) {
        QVERIFY(comp.setOutputSdrBrightness(scene.out, i == 0 ? 203.0f : 300.0f));
        QVERIFY(scene.frame(0, true));
        const QRgb rest = scene.picture().pixel(200, 180);
        expected[i] = {double(qRed(rest)), double(qGreen(rest)), double(qBlue(rest)), 255.0};
    }
    QVERIFY(std::abs(expected[0][1] - expected[1][1]) > 4.0);
    scene.animate();
    QVERIFY(comp.setViewGeometry(vid, RectI{70, 70, 300, 260}, false));
    QVERIFY(scene.frame(20));
    QVERIFY2(difference(scene.picture().pixel(200, 180), expected[0]) <= 1.0,
             described(scene.picture().pixel(200, 180), expected[0]).constData());
    QVERIFY(comp.setOutputSdrBrightness(scene.out, 300.0f));
    QVERIFY(scene.frame(40, true));
    QVERIFY(comp.activeLayoutCrossfadeForView(vid) != nullptr);
    QVERIFY2(difference(scene.picture().pixel(200, 180), expected[1]) <= 3.0,
             described(scene.picture().pixel(200, 180), expected[1]).constData());
    win.destroy();
}

/// The picture that fades after a close has the colors of the window.
void Phase12EffectsTest::aClosedWindowKeepsTheHighlightsOnAnHdrOutput()
{
    MorphPixels scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
    }
    QVERIFY(scene.init());
    Compositor& comp = scene.comp;
    QVERIFY(comp.setOutputHdr(scene.out, true));
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 240, 200, 0xFF40B830u));
    const ViewId vid = comp.views().ids().front();
    CommittedSurfaceHot& committed = comp.surfaces().hot(comp.views().hot(vid)->surface)->committed;
    committed.hasColorDescription = true;
    committed.colorDescription = makeHdrPqImageDescription(1000.0f, 400.0f, 0.005f, 203.0f);
    QVERIFY(comp.setViewGeometry(vid, RectI{80, 80, 240, 200}, false));
    QVERIFY(scene.frame(0, true));
    const QRgb rest = scene.picture().pixel(200, 180);
    const Premultiplied expected{double(qRed(rest)), double(qGreen(rest)), double(qBlue(rest)), 255.0};
    scene.animate();
    EffectsConfig fx = comp.effectsConfig();
    fx.windowAnimMs = 1000;
    comp.setEffectsConfig(fx);
    win.destroy();
    pumpWayland(scene.client.display, comp, 8);
    QCOMPARE(comp.ghostCount(), std::size_t{1});
    QVERIFY(scene.frame(0, true));
    QCOMPARE(comp.ghostCount(), std::size_t{1});
    const QRgb shown = scene.picture().pixel(200, 180);
    QVERIFY2(difference(shown, expected) <= 2.0, described(shown, expected).constData());
}

/// A side of the cube gets the same part of the light on an SDR output and on an HDR one.
void Phase12EffectsTest::theSidesOfTheCubeAreAsDarkOnAnHdrOutput()
{
    MorphPixels scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
    }
    QVERIFY(scene.init());
    Compositor& comp = scene.comp;
    std::vector<WorkspaceId> workspaces = comp.workspaces().ids();
    while (workspaces.size() < 4) {
        workspaces.push_back(comp.createWorkspace());
        QVERIFY(workspaces.back().isValid());
    }
    std::array<TestToplevel, 4> windows;
    for (std::size_t w = 0; w < windows.size(); ++w) {
        QVERIFY(comp.activateWorkspace(workspaces[w]) || w == 0);
        QVERIFY(windows[w].map(scene.client, comp, 640, 480, 0xFFFFFFFFu));
        const ViewId vid = comp.views().ids().back();
        QVERIFY(comp.setViewGeometry(vid, RectI{0, 0, 640, 480}, false));
        comp.moveViewToWorkspace(vid, workspaces[w]);
    }
    comp.activateWorkspace(workspaces[0]);
    std::array<std::array<double, 2>, 2> parts{};
    for (const bool hdr : {false, true}) {
        QVERIFY(comp.setOutputHdr(scene.out, hdr));
        const auto lightAt = [&](const QImage& image, int x) {
            const double value = qGreen(image.pixel(x, 240));
            return hdr ? lightOfPq(value) : std::pow((value / 255.0 + 0.055) / 1.055, 2.4);
        };
        QVERIFY(scene.frame(0, true));
        const double white = lightAt(scene.picture(), 240);
        comp.setWorkspaceCube(true);
        comp.beginWorkspaceCubeDrag(320.0, 240.0);
        comp.updateWorkspaceCubeDrag(220.0, 240.0);
        QVERIFY(scene.frame(0, true));
        const QImage image = scene.picture();
        parts[hdr ? 1 : 0] = {lightAt(image, 200) / white, lightAt(image, 440) / white};
        comp.endWorkspaceCubeDrag();
        comp.setWorkspaceCube(false);
        comp.activateWorkspace(workspaces[0]);
    }
    for (std::size_t side = 0; side < 2; ++side) {
        const QByteArray text = QByteArray::number(parts[0][side]) + " and " + QByteArray::number(parts[1][side]);
        QVERIFY2(parts[0][side] > 0.1 && std::abs(parts[0][side] - parts[1][side]) < 0.03, text.constData());
    }
    QVERIFY(std::min(parts[0][0], parts[0][1]) < 0.9);
    for (TestToplevel& win : windows) {
        win.destroy();
    }
}

void Phase12EffectsTest::aCaptureOfAnHdrOutputHasTheColorsOfAnSdrOne_data()
{
    QTest::addColumn<QColor>("color");
    QTest::newRow("white") << QColor(255, 255, 255);
    QTest::newRow("light gray") << QColor(220, 220, 220);
    QTest::newRow("gray") << QColor(128, 128, 128);
    QTest::newRow("orange") << QColor(255, 144, 32);
    QTest::newRow("yellow") << QColor(255, 255, 0);
    QTest::newRow("blue") << QColor(0, 0, 255);
}

void Phase12EffectsTest::aCaptureOfAnHdrOutputHasTheColorsOfAnSdrOne()
{
    QFETCH(const QColor, color);
    MorphPixels scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
    }
    QVERIFY(scene.init());
    scene.comp.setBackgroundColor({color.redF(), color.greenF(), color.blueF(), 1.0f});
    for (const bool hdr : {false, true}) {
        QVERIFY(scene.comp.setOutputHdr(scene.out, hdr));
        QVERIFY(scene.frame(hdr ? 60 : 0, true));
        const QColor shown = scene.screenCapture().pixelColor(320, 240);
        QVERIFY2(std::abs(shown.red() - color.red()) <= 1 && std::abs(shown.green() - color.green()) <= 1
                     && std::abs(shown.blue() - color.blue()) <= 1,
                 qPrintable(QStringLiteral("%1: captured %2, wanted %3")
                                .arg(hdr ? QStringLiteral("HDR") : QStringLiteral("SDR"), shown.name(), color.name())));
    }
}

void Phase12EffectsTest::aCaptureOfAnHdrOutputShowsTheHighlights()
{
    MorphPixels scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
    }
    QVERIFY(scene.init());
    Compositor& comp = scene.comp;
    QVERIFY(comp.setOutputHdr(scene.out, true));
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 240, 200, 0xFF000000u));
    QVERIFY(comp.setViewGeometry(comp.views().ids().front(), RectI{80, 80, 240, 200}, false));
    for (const SurfaceId id : comp.surfaces().ids()) {
        comp.surfaces().hot(id)->committed.hasColorDescription = true;
        comp.surfaces().hot(id)->committed.colorDescription =
            makeHdrPqImageDescription(1000.0f, 400.0f, 0.005f, 203.0f);
    }
    // Orange in PQ, from about the white of SDR to five times as bright. Each step stays different, and it stays
    // orange.
    QColor before;
    std::uint64_t ms = 0;
    for (const std::uint32_t argb : {0xFF947050u, 0xFFA07858u, 0xFFB08860u, 0xFFC09870u}) {
        scene.recolor(win, argb);
        QVERIFY(scene.frame(ms += 60, true));
        const QColor shown = scene.screenCapture().pixelColor(200, 180);
        QCOMPARE_GT(shown.red(), shown.green());
        QCOMPARE_GT(shown.green(), shown.blue());
        if (before.isValid()) {
            QCOMPARE_GE(shown.red(), before.red());
            QCOMPARE_GT(shown.green(), before.green());
            QCOMPARE_GT(shown.blue(), before.blue());
        }
        before = shown;
    }
}

void Phase12EffectsTest::whiteIsAsBrightInEachViewOfTheDesktop_data()
{
    QTest::addColumn<QString>("shown");
    QTest::addColumn<bool>("isGray"); // White has the same value in sRGB and in linear light, and gray does not.
    for (const char* const shown : {"switch", "overview", "wall", "cube", "peek", "strip"}) {
        QTest::addRow("%s, white", shown) << QString::fromLatin1(shown) << false;
        QTest::addRow("%s, gray", shown) << QString::fromLatin1(shown) << true;
    }
}

/// Each of them has a plan of its own for the output. The plan needs the colors of the output too.
void Phase12EffectsTest::whiteIsAsBrightInEachViewOfTheDesktop()
{
    QFETCH(const QString, shown);
    QFETCH(const bool, isGray);
    MorphPixels scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
    }
    QVERIFY(scene.init());
    Compositor& comp = scene.comp;
    const std::uint32_t color = isGray ? 0xFF808080u : 0xFFFFFFFFu;
    const float level = isGray ? 128.0f / 255.0f : 1.0f;
    comp.setBackgroundColor({level, level, level, 1.0f});
    QVERIFY(comp.setOutputHdr(scene.out, true));
    std::vector<WorkspaceId> workspaces = comp.workspaces().ids();
    while (workspaces.size() < 4) {
        workspaces.push_back(comp.createWorkspace());
        QVERIFY(workspaces.back().isValid());
    }
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 640, 480, color));
    QVERIFY(comp.setViewGeometry(comp.views().ids().front(), RectI{0, 0, 640, 480}, false));
    QVERIFY(scene.frame(0, true));
    const int rest = qGreen(scene.picture().pixel(320, 240));
    // A capture of the screen is sRGB.
    std::vector<std::uint8_t> captured(std::size_t{640} * 480 * 4);
    const auto captureOfScreen = [&](std::vector<std::uint8_t>& pixels) {
        const ImageCaptureHooks& hooks = comp.imageCaptureHooks();
        return hooks.captureOutputRgba(hooks.userData, scene.out, /*paintCursors=*/false, pixels.data(), 640, 480,
                                       640 * 4);
    };
    QVERIFY(captureOfScreen(captured));
    const int restInCapture = captured[(std::size_t{240} * 640 + 320) * 4 + 1];
    QVERIFY(showDesktopView(scene, shown, workspaces[1]));
    const QImage image = scene.picture();
    int brightest = 0;
    int sameAsAtRest = 0;
    for (int y = 0; y < image.height(); ++y) {
        for (int x = 0; x < image.width(); ++x) {
            const int value = qGreen(image.pixel(x, y));
            brightest = std::max(brightest, value);
            sameAsAtRest += std::abs(value - rest) <= 1 ? 1 : 0;
        }
    }
    QVERIFY(captureOfScreen(captured));
    int sameInCapture = 0;
    for (std::size_t at = 1; at < captured.size(); at += 4) {
        sameInCapture += std::abs(captured[at] - restInCapture) <= 1 ? 1 : 0;
    }
    QCOMPARE_GT(sameInCapture, 640 * 480 / 20);
    QVERIFY(isGray || brightest <= rest + 1); // The overview has lines that are brighter than gray.
    QCOMPARE_GT(sameAsAtRest, 640 * 480 / 20);
    win.destroy();
}

void Phase12EffectsTest::anHdrWindowKeepsItsColorInEachViewOfTheDesktop_data()
{
    QTest::addColumn<QString>("shown");
    QTest::addColumn<bool>("isTranslucent");
    QTest::addColumn<bool>("isP3");
    for (const char* const shown : {"switch", "overview", "wall", "cube", "peek", "strip"}) {
        QTest::addRow("%s", shown) << QString::fromLatin1(shown) << false << false;
        QTest::addRow("%s, translucent", shown) << QString::fromLatin1(shown) << true << false;
        QTest::addRow("%s on a Display P3 output", shown) << QString::fromLatin1(shown) << false << true;
    }
}

void Phase12EffectsTest::anHdrWindowKeepsItsColorInEachViewOfTheDesktop()
{
    QFETCH(const QString, shown);
    QFETCH(const bool, isTranslucent);
    QFETCH(const bool, isP3);
    MorphPixels scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
    }
    QVERIFY(scene.init());
    Compositor& comp = scene.comp;
    QVERIFY(comp.setOutputHdr(scene.out, true));
    if (isP3) {
        ColorImageDescription& color = comp.outputs().hot(scene.out)->colorDescription;
        color.primaries = ColorPrimaries::DisplayP3;
        color.primariesCoords = namedPrimariesCoords(ColorPrimaries::DisplayP3);
    }
    std::vector<WorkspaceId> workspaces = comp.workspaces().ids();
    while (workspaces.size() < 4) {
        workspaces.push_back(comp.createWorkspace());
        QVERIFY(workspaces.back().isValid());
    }
    // The ground of the overview, which shows through a translucent window.
    comp.setBackgroundColor({0.03f, 0.04f, 0.07f, 1.0f});
    DecorationStyle style = comp.decorationStyle();
    style.desktopColor = {0.03f, 0.04f, 0.07f, 1.0f};
    style.accentColor = {0.03f, 0.04f, 0.07f, 1.0f};
    style.shadeColor = {0.03f, 0.04f, 0.07f, 0.0f};
    comp.setDecorationStyle(style);
    // An orange that is brighter than the white of SDR.
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 640, 480, isTranslucent ? 0x80584430u : 0xFFB08860u));
    QVERIFY(comp.setViewGeometry(comp.views().ids().front(), RectI{0, 0, 640, 480}, false));
    for (const SurfaceId id : comp.surfaces().ids()) {
        comp.surfaces().hot(id)->committed.hasColorDescription = true;
        comp.surfaces().hot(id)->committed.colorDescription =
            makeHdrPqImageDescription(1000.0f, 400.0f, 0.005f, 203.0f);
    }
    QVERIFY(scene.frame(0, true));
    const QColor rest = scene.picture().pixelColor(320, 240);
    QVERIFY(showDesktopView(scene, shown, workspaces[1]));
    const QImage image = scene.picture();
    int same = 0;
    for (int y = 0; y < image.height(); ++y) {
        for (int x = 0; x < image.width(); ++x) {
            const QColor now = image.pixelColor(x, y);
            same += std::abs(now.red() - rest.red()) <= 1 && std::abs(now.green() - rest.green()) <= 1
                    && std::abs(now.blue() - rest.blue()) <= 1
                ? 1
                : 0;
        }
    }
    QVERIFY2(same > 640 * 480 / 20,
             qPrintable(QStringLiteral("%1 pixels have the color %2, the middle has %3")
                            .arg(same)
                            .arg(rest.name(), image.pixelColor(320, 240).name())));
    QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    win.destroy();
}

void Phase12EffectsTest::aTiltedMorphThatIsTooLargeForALayerIsSolid()
{
    MorphPixels scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
    }
    QVERIFY(scene.init());
    Compositor& comp = scene.comp;
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 160, 120, 0xFFCC3344u));
    const ViewId vid = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(vid, RectI{240, 180, 160, 120}, false));
    Transform3DState tr;
    tr.view = vid;
    tr.active = true;
    tr.rotateXDeg = 20.0f;
    comp.setViewTransform3D(vid, tr);
    QVERIFY(scene.frame(0, true));
    scene.animate();
    const int limit = scene.gpu.rhi()->resourceLimit(QRhi::TextureSizeMax);
    QVERIFY(comp.setViewGeometry(vid, RectI{320 - limit, 180, 2 * limit, 120}, false));
    const std::uint64_t layersBefore = scene.renderer.stats().crossfadeLayers;
    QVERIFY(scene.frame(70));
    const LayoutCrossfadeState* const cf = comp.activeLayoutCrossfadeForView(vid);
    QVERIFY(cf != nullptr);
    QVERIFY(cf->interpolatedRect().width > limit);
    QCOMPARE(scene.renderer.stats().crossfadeLayers, layersBefore);
    const QRgb middle = scene.picture().pixel(320, 240);
    QVERIFY2(difference(middle, premultiplied(0xFFCC3344u)) <= 1.0,
             described(middle, premultiplied(0xFFCC3344u)).constData());
    win.destroy();
}

/// The tilt moves a part of the window from the left of the output into it.
void Phase12EffectsTest::aTiltedMorphShowsThePartFromOutsideTheOutput()
{
    MorphPixels scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
    }
    QVERIFY(scene.init());
    Compositor& comp = scene.comp;
    TestToplevel win;
    QVERIFY(win.map(scene.client, comp, 160, 120, 0xFFCC3344u));
    const ViewId vid = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(vid, RectI{-100, 180, 240, 120}, false));
    Transform3DState tr;
    tr.view = vid;
    tr.active = true;
    tr.rotateYDeg = 60.0f;
    comp.setViewTransform3D(vid, tr);
    QVERIFY(scene.frame(0, true));
    QCOMPARE(scene.picture().pixel(3, 240), qRgb(0xCC, 0x33, 0x44));
    scene.animate();
    QVERIFY(comp.setViewGeometry(vid, RectI{-100, 160, 240, 160}, false));
    std::size_t targets = 0;
    for (const std::uint64_t ms : {1, 20, 40, 60, 90, 120}) {
        QVERIFY(scene.frame(ms));
        QVERIFY(comp.activeLayoutCrossfadeForView(vid) != nullptr);
        QCOMPARE(scene.picture().pixel(3, 240), qRgb(0xCC, 0x33, 0x44));
        // The layer has a new size in each frame, and it replaces the last one.
        targets = targets == 0 ? scene.renderer.renderTargetPool().size() : targets;
        QCOMPARE(scene.renderer.renderTargetPool().size(), targets);
    }
    win.destroy();
}

void Phase12EffectsTest::analyticShadowGaussianAndCutout()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{makeOutputSpec(400, 300)};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-p12-shadow"));
    QVERIFY(!comp.outputs().ids().empty());
    const OutputId outId = comp.outputs().ids().front();

    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
    }
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    renderer.attachCompositor(comp);
    auto cleanup = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
        renderer.shutdown();
        comp.shutdown();
        gpu.shutdown();
    });
    renderer.onOutputAdded(outId, 400, 300);

    // Bright white background so shadow darkening is unambiguous.
    comp.setBackgroundColor({1.0f, 1.0f, 1.0f, 1.0f});

    // Enable SSD with analytic shadow and translucent window interior to prove zero interior tint.
    DecorationStyle style;
    style.enabled = true;
    style.titleBarHeight = 24;
    style.borderWidth = 0;
    style.cornerRadii = {10, 10, 10, 10};
    style.shadowEnabled = true;
    style.shadowRadius = 24;
    style.shadowOffsetX = 0;
    style.shadowOffsetY = 6;
    style.shadowColor = {0.0f, 0.0f, 0.0f, 0.85f};
    comp.setDecorationStyle(style);

    EffectsConfig fx = comp.effectsConfig();
    fx.analyticShadows = true;
    comp.setEffectsConfig(fx);

    TestClient client;
    QVERIFY(client.connect(comp.display().socketName(), comp));
    TestToplevel win;
    // Completely transparent client buffer (alpha = 0) so any shadow tint inside cutout would show immediately!
    QVERIFY(win.map(client, comp, 140, 100, 0x00000000u, /*requestSsd=*/true));
    QCOMPARE(comp.views().size(), std::size_t{1});
    QVERIFY(!comp.views().ids().empty());
    const ViewId vid = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(vid, RectI{120, 90, 140, 100}, /*interactive=*/false));
    const ViewHot* const vh = comp.views().hot(vid);
    QVERIFY(vh != nullptr && vh->viewRootNode.isValid());
    // Attach an analytic Gaussian shadow node with a cutout to verify Scene and Renderer shadow math directly.
    // Server-side decoration shadows now run through the Tier 1 shadow shader pack.
    const RectI frameLocal{0, -style.titleBarHeight, 140, 100 + style.titleBarHeight};
    const std::int32_t sr = style.shadowRadius;
    const RectI shadowLocal{frameLocal.x - sr + style.shadowOffsetX, frameLocal.y - sr + style.shadowOffsetY,
                            frameLocal.width + 2 * sr, frameLocal.height + 2 * sr};
    const RectI shadowCutoutLocal{frameLocal.x - shadowLocal.x, frameLocal.y - shadowLocal.y, frameLocal.width,
                                  frameLocal.height};
    const NodeId shadowNode = comp.scene().createNode(NodeKind::Rect, vh->viewRootNode, "test-analytic-shadow");
    QVERIFY(shadowNode.isValid());
    comp.scene().setView(shadowNode, vid);
    comp.scene().setGeometry(shadowNode, shadowLocal);
    comp.scene().setColor(shadowNode, style.shadowColor);
    comp.scene().setOpaque(shadowNode, false);
    comp.scene().setCornerRadii(shadowNode, style.cornerRadii);
    comp.scene().setCutout(shadowNode, shadowCutoutLocal, style.cornerRadii);
    comp.scene().setShadowParams(shadowNode, static_cast<float>(sr), static_cast<float>(style.shadowOffsetX),
                                 static_cast<float>(style.shadowOffsetY));
    comp.scene().setEnabled(shadowNode, true);
    comp.damageAllOutputs();

    QImage img;
    QVERIFY(renderer.captureOutput(comp, outId, img));
    QCOMPARE(img.width(), 400);
    QCOMPARE(img.height(), 300);
    QVERIFY(renderer.stats().analyticShadowDraws > 0);

    // 1. Center of transparent window interior (190, 140) must remain pure white (cutout = zero shadow tint!).
    const QColor inside = img.pixelColor(190, 140);
    QVERIFY2(inside.red() >= 250 && inside.green() >= 250 && inside.blue() >= 250,
             qPrintable(
                 QStringLiteral("Interior tinted: %1,%2,%3").arg(inside.red()).arg(inside.green()).arg(inside.blue())));

    // 2. Just below window bottom edge (190, 194) must show smooth Gaussian shadow darkening,
    // monotonically lightening further away (190, 206) and returning to white outside shadow (190, 240).
    const QColor nearShadow = img.pixelColor(190, 194);
    const QColor midShadow = img.pixelColor(190, 206);
    const QColor farOutside = img.pixelColor(190, 240);
    QVERIFY2(nearShadow.red() < 220,
             qPrintable(QStringLiteral("Expected shadow near edge, got %1").arg(nearShadow.red())));
    QVERIFY2(midShadow.red() > nearShadow.red(), "Gaussian shadow must lighten with distance");
    QVERIFY2(farOutside.red() >= 250, "Far outside shadow must stay pure white");

    win.destroy();
    client.disconnect();
}

void Phase12EffectsTest::staticBlurCacheAndInvalidation()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{makeOutputSpec(256, 256)};
    specs.front().hdrCapable = true;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-p12-sblur"));
    QVERIFY(!comp.outputs().ids().empty());
    const OutputId outId = comp.outputs().ids().front();

    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
    }
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    renderer.attachCompositor(comp);
    auto cleanup = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
        renderer.shutdown();
        comp.shutdown();
        gpu.shutdown();
    });
    renderer.onOutputAdded(outId, 256, 256);

    // High-contrast vertical split in BACKGROUND layer: left black, right bright red.
    comp.setBackgroundColor({0.0f, 0.0f, 0.0f, 1.0f});
    const NodeId bgRect = comp.scene().createNode(NodeKind::Rect, comp.layerRoot(0), "bg-red-half");
    comp.scene().setGeometry(bgRect, RectI{128, 0, 128, 256});
    comp.scene().setColor(bgRect, {1.0f, 0.0f, 0.0f, 1.0f});
    comp.scene().setOpaque(bgRect, true);

    // Static-backdrop blur node spanning across the sharp x = 128 seam.
    const NodeId blurNode = comp.scene().createNode(NodeKind::Blur, comp.windowsLayerRoot(), "static-blur");
    comp.scene().setGeometry(blurNode, RectI{88, 64, 80, 128});
    BlurParams bp;
    bp.strength = 1.0f;
    bp.radiusPx = 14;
    bp.optimizedStaticBackdrop = true;
    comp.scene().setBlurParams(blurNode, bp);
    comp.markStaticBackdropDirty();
    comp.damageAllOutputs();

    QImage img1;
    QVERIFY(renderer.captureOutput(comp, outId, img1));
    QCOMPARE(renderer.stats().staticBlurCacheRebuilds, std::uint64_t{1});
    QVERIFY(renderer.stats().staticBlurFastDraws >= 1);

    // Pixel just left of the seam inside the blur region (124, 128) must have blurred red bleed (> 20),
    // while pixel just left of the seam OUTSIDE the blur region (124, 16) stays pure black (< 5).
    const QColor blurredLeft = img1.pixelColor(124, 128);
    const QColor unblurredLeft = img1.pixelColor(124, 16);
    QVERIFY2(blurredLeft.red() > 20,
             qPrintable(QStringLiteral("Expected red bleed into blur, got %1").arg(blurredLeft.red())));
    QVERIFY2(unblurredLeft.red() < 5,
             qPrintable(QStringLiteral("Expected sharp black outside blur, got %1").arg(unblurredLeft.red())));

    // Frame 2: damaging only the windows layer MUST reuse cached static blur (zero rebuilds!).
    comp.damageGlobalRect(RectI{88, 64, 80, 128});
    QCOMPARE(renderer.renderFrame(comp, 16), std::uint32_t{1});
    QCOMPARE(renderer.stats().staticBlurCacheRebuilds, std::uint64_t{1});

    // Mutating BACKGROUND color/layer and marking dirty MUST invalidate and rebuild the cache.
    comp.scene().setColor(bgRect, {0.0f, 1.0f, 0.0f, 1.0f});
    comp.markStaticBackdropDirty();
    comp.damageAllOutputs();
    QCOMPARE(renderer.renderFrame(comp, 32), std::uint32_t{1});
    QCOMPARE(renderer.stats().staticBlurCacheRebuilds, std::uint64_t{2});

    QImage img2;
    QVERIFY(renderer.captureOutput(comp, outId, img2));
    const QColor blurredGreen = img2.pixelColor(124, 128);
    QVERIFY2(blurredGreen.green() > 20 && blurredGreen.red() < 10,
             qPrintable(QStringLiteral("Expected green after cache invalidation, got r=%1 g=%2")
                            .arg(blurredGreen.red())
                            .arg(blurredGreen.green())));

    // A capture is the first one that needs the blur in the format of an HDR output.
    QVERIFY(comp.setOutputHdr(outId, true));
    std::vector<std::uint8_t> capture(std::size_t{256} * 256 * 4);
    QVERIFY(comp.imageCaptureHooks().captureOutputRgba(comp.imageCaptureHooks().userData, outId,
                                                       /*paintCursors=*/false, capture.data(), 256, 256, 256 * 4));
    QCOMPARE(renderer.stats().staticBlurCacheRebuilds, std::uint64_t{3});
    const std::size_t at = (std::size_t{128} * 256 + 124) * 4;
    QVERIFY2(capture[at + 1] > 20, qPrintable(QString::number(capture[at + 1])));
}

void Phase12EffectsTest::liveBlurTwoStepDamageAndAlphaMask()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{makeOutputSpec(256, 256)};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-p12-lblur"));
    QVERIFY(!comp.outputs().ids().empty());
    const OutputId outId = comp.outputs().ids().front();

    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
    }
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    renderer.attachCompositor(comp);
    auto cleanup = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
        renderer.shutdown();
        comp.shutdown();
        gpu.shutdown();
    });
    renderer.onOutputAdded(outId, 256, 256);

    // Blue half on right of windows layer (so live blur must capture windows layer, not just static background).
    comp.setBackgroundColor({0.0f, 0.0f, 0.0f, 1.0f});
    const NodeId blueWin = comp.scene().createNode(NodeKind::Rect, comp.windowsLayerRoot(), "win-blue-half");
    comp.scene().setGeometry(blueWin, RectI{128, 0, 128, 256});
    comp.scene().setColor(blueWin, {0.0f, 0.0f, 1.0f, 1.0f});
    comp.scene().setOpaque(blueWin, true);

    // Client surface whose top half is transparent (alpha=0) and bottom half is semi-opaque (alpha=200),
    // linked to a live BlurBackdrop node with ignoreAlphaThreshold = 0.5.
    TestClient client;
    QVERIFY(client.connect(comp.display().socketName(), comp));
    TestToplevel win;
    QVERIFY(win.map(client, comp, 80, 120, 0x00000000u, /*requestSsd=*/false));
    for (int y = 60; y < 120; ++y) {
        for (int x = 0; x < 80; ++x) {
            // Subtle dark semi-opaque tint (alpha 0xC8 = 200 > 0.5*255) on bottom half.
            win.buf.pixels[y * 80 + x] = 0xC8101010u;
        }
    }
    wl_surface_attach(win.surface, win.buf.buffer, 0, 0);
    wl_surface_damage_buffer(win.surface, 0, 0, 80, 120);
    wl_surface_commit(win.surface);
    pumpWayland(client.display, comp, 6);

    QVERIFY(!comp.views().ids().empty());
    const ViewId vid = comp.views().ids().front();
    const ViewHot* vh = comp.views().hot(vid);
    QVERIFY(vh != nullptr);
    QVERIFY(comp.setViewGeometry(vid, RectI{88, 68, 80, 120}, /*interactive=*/false));

    // Add live blur node right before client surface containerNode, linked to vh->surface for alpha masking.
    const NodeId liveBlurNode = comp.scene().createNode(NodeKind::Blur, vh->viewRootNode, "live-blur");
    const SurfaceHot* sh = comp.surfaces().hot(vh->surface);
    QVERIFY(sh != nullptr);
    comp.scene().placeBefore(liveBlurNode, sh->containerNode);
    comp.scene().setSurface(liveBlurNode, vh->surface);
    comp.scene().setGeometry(liveBlurNode, RectI{0, 0, 80, 120});
    BlurParams lbp;
    lbp.strength = 1.0f;
    lbp.radiusPx = 12;
    lbp.ignoreAlphaThreshold = 0.5f;
    lbp.optimizedStaticBackdrop = false;
    comp.scene().setBlurParams(liveBlurNode, lbp);

    // 1. Verify exact two-step blur damage expansion on partial damage near the live blur!
    {
        OutputDamageRing::DamageList partialDmg;
        partialDmg.add(RectI{120, 100, 16, 16});
        OutputFramePlan plan(comp.frameArena().resource());
        buildOutputFramePlan(comp, outId, partialDmg, SoftwareCursorState{}, DebugRenderMode::None,
                             comp.backgroundColor(), comp.frameArena(), plan);
        QVERIFY(plan.hasLiveBlur);
        QVERIFY(!plan.fbDamageClipsPx.isEmpty());
        QVERIFY2(plan.fbDamageClipsPx.totalArea() > 16 * 16, "Step 1 must expand fbDamageClipsPx inside live blur");
        QVERIFY2(!plan.blurPaddingPx.isEmpty(), "Step 2 must compute non-empty blurPaddingPx for partial damage");
        // Full output damage MUST skip blurPaddingPx (empty).
        OutputDamageRing::DamageList fullDmg;
        fullDmg.add(RectI{0, 0, 256, 256});
        OutputFramePlan fullPlan(comp.frameArena().resource());
        buildOutputFramePlan(comp, outId, fullDmg, SoftwareCursorState{}, DebugRenderMode::None, comp.backgroundColor(),
                             comp.frameArena(), fullPlan);
        QVERIFY(fullPlan.blurPaddingPx.isEmpty());
        // Full output damage in several pieces is full damage too.
        OutputDamageRing::DamageList piecesDmg;
        piecesDmg.add(RectI{120, 100, 16, 16});
        piecesDmg.add(RectI{0, 0, 256, 256});
        QVERIFY(piecesDmg.size() > 1);
        OutputFramePlan piecesPlan(comp.frameArena().resource());
        buildOutputFramePlan(comp, outId, piecesDmg, SoftwareCursorState{}, DebugRenderMode::None,
                             comp.backgroundColor(), comp.frameArena(), piecesPlan);
        QVERIFY(piecesPlan.blurPaddingPx.isEmpty());
        QVERIFY(piecesPlan.hasFullDamage());
    }

    // 2. Render on Vulkan and verify live blur + alpha masking:
    comp.damageAllOutputs();
    QImage img;
    QVERIFY(renderer.captureOutput(comp, outId, img));
    QVERIFY(renderer.stats().liveBlurDraws >= 1);

    // Top half of window (y = 68..127) has alpha = 0 <= 0.5 -> blur MUST be masked out!
    // So pixel (124, 90) (just left of the x=128 seam) remains sharp black (blue < 5).
    const QColor maskedTop = img.pixelColor(124, 90);
    QVERIFY2(maskedTop.blue() < 5,
             qPrintable(QStringLiteral("Expected alpha-masked top half unblurred, got b=%1").arg(maskedTop.blue())));

    // Bottom half of window (y = 128..187) has alpha = 200/255 > 0.5 -> blur MUST bleed blue across x=128!
    const QColor blurredBottom = img.pixelColor(124, 155);
    QVERIFY2(
        blurredBottom.blue() > 20,
        qPrintable(QStringLiteral("Expected live-blurred bottom half blue bleed, got b=%1").arg(blurredBottom.blue())));

    win.destroy();
    client.disconnect();
}

void Phase12EffectsTest::wobblySpringPhysicsAndMeshRender()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    // 1. Unit-verify 4x4 spring lattice physics, displacement during grab, and settling to rest.
    WobblyMesh mesh;
    const RectI startGeom{100, 100, 200, 150};
    mesh.init(ViewId{}, startGeom, 0.18f, 0.78f);
    QVERIFY(mesh.isAtRest());
    mesh.beginGrab(startGeom, 200.0, 120.0, 1'000'000'000ULL);
    mesh.updateTarget(RectI{260, 140, 200, 150});
    QVERIFY(mesh.step(1'016'000'000ULL));
    // Grabbed point moves with target while opposite corner lags behind (non-zero deformation!).
    const RectI deformedBounds = mesh.boundingBox();
    QVERIFY2(
        deformedBounds.width > 200,
        qPrintable(QStringLiteral("Expected stretched wobbly bbox width > 200, got %1").arg(deformedBounds.width)));
    mesh.endGrab();
    std::uint64_t tNs = 1'032'000'000ULL;
    bool settled = false;
    for (int i = 0; i < 300; ++i) {
        if (!mesh.step(tNs)) {
            settled = true;
            break;
        }
        tNs += 16'000'000ULL;
    }
    QVERIFY2(settled && mesh.isAtRest(), "Wobbly 4x4 damped spring lattice must settle cleanly to rest");

    // 2. End-to-end interactive move grab with wobbly enabled on Vulkan (wobbly.vert + wobbly.frag).
    Compositor comp;
    std::vector<OutputSpec> specs{makeOutputSpec(512, 384)};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-p12-wobbly"));
    QVERIFY(!comp.outputs().ids().empty());
    const OutputId outId = comp.outputs().ids().front();

    EffectsConfig fx = comp.effectsConfig();
    fx.wobblyEnabled = true;
    comp.setEffectsConfig(fx);

    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
    }
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    renderer.attachCompositor(comp);
    auto cleanup = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
        renderer.shutdown();
        comp.shutdown();
        gpu.shutdown();
    });
    renderer.onOutputAdded(outId, 512, 384);

    TestClient client;
    QVERIFY(client.connect(comp.display().socketName(), comp));
    TestToplevel win;
    QVERIFY(win.map(client, comp, 160, 120, 0xFF00CC44u, /*requestSsd=*/false));
    QVERIFY(!comp.views().ids().empty());
    const ViewId vid = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(vid, RectI{80, 80, 160, 120}, /*interactive=*/false));

    comp.setClockOverrideNs(2'000'000'000ULL);
    comp.injectPointerMotionAbsolute(10, 120.0, 100.0);
    QVERIFY(comp.beginInteractiveMove(vid, BTN_LEFT));
    comp.injectPointerMotionAbsolute(26, 220.0, 140.0);
    comp.setClockOverrideNs(2'016'000'000ULL);
    QVERIFY(comp.activeWobblyForView(vid) != nullptr);

    QImage img;
    QVERIFY(renderer.captureOutput(comp, outId, img));
    QVERIFY2(renderer.stats().wobblyDraws >= 1, "Expected Vulkan wobbly mesh draw call");
    // Verify green window pixels actually landed in the deformed region.
    int greenPixels = 0;
    for (int y = 60; y < 300; y += 4) {
        for (int x = 60; x < 420; x += 4) {
            const QColor c = img.pixelColor(x, y);
            if (c.green() > 150 && c.red() < 60) {
                ++greenPixels;
            }
        }
    }
    QVERIFY2(greenPixels > 100, qPrintable(QStringLiteral("Expected green wobbly pixels, got %1").arg(greenPixels)));

    comp.endInteractiveGrab(false);
    win.destroy();
    client.disconnect();
}

void Phase12EffectsTest::layoutCrossfadeAndDragCancel()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{makeOutputSpec(640, 480)};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-p12-xfade"));
    QVERIFY(!comp.outputs().ids().empty());
    const OutputId outId = comp.outputs().ids().front();

    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
    }
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    renderer.attachCompositor(comp);
    auto cleanup = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
        renderer.shutdown();
        comp.shutdown();
        gpu.shutdown();
    });
    renderer.onOutputAdded(outId, 640, 480);

    TestClient client;
    QVERIFY(client.connect(comp.display().socketName(), comp));
    TestToplevel win;
    QVERIFY(win.map(client, comp, 200, 150, 0xFFCC3344u, /*requestSsd=*/false));
    QVERIFY(!comp.views().ids().empty());
    const ViewId vid = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(vid, RectI{40, 40, 200, 150}, /*interactive=*/false));
    // Render one frame so surface texture exists for GPU snapshot capture.
    QCOMPARE(renderer.renderFrame(comp, 0, true), std::uint32_t{1});

    EffectsConfig fx = comp.effectsConfig();
    fx.animationsEnabled = true;
    fx.layoutTransitionMs = 200;
    comp.setEffectsConfig(fx);

    comp.setClockOverrideNs(5'000'000'000ULL);
    // Programmatic layout change MUST start a snapshot crossfade.
    QVERIFY(comp.setViewGeometry(vid, RectI{300, 160, 260, 200}, /*interactive=*/false));
    const LayoutCrossfadeState* cf = comp.activeLayoutCrossfadeForView(vid);
    QVERIFY(cf != nullptr);
    QVERIFY(cf->snapshotTextureId != 0);
    QVERIFY(comp.viewHasNonOpaqueEffect(vid));

    // Advance halfway (100ms) and render the crossfade frame cleanly on Vulkan.
    comp.setClockOverrideNs(5'100'000'000ULL);
    QCOMPARE(renderer.renderFrame(comp, 100), std::uint32_t{1});
    cf = comp.activeLayoutCrossfadeForView(vid);
    QVERIFY(cf != nullptr);
    QVERIFY(cf->progress > 0.1f && cf->progress < 0.95f);

    // Starting an interactive drag MUST cancel any active layout crossfade immediately (workspace#6 item 12).
    QVERIFY(comp.beginInteractiveMove(vid, BTN_LEFT));
    QVERIFY(comp.activeLayoutCrossfadeForView(vid) == nullptr);
    comp.endInteractiveGrab(false);

    win.destroy();
    client.disconnect();
}

void Phase12EffectsTest::retargetedMorphKeepsTheShownContent_data()
{
    QTest::addColumn<bool>("shadows");
    QTest::addColumn<bool>("subsurface");
    QTest::addColumn<bool>("cropped");
    QTest::newRow("plain") << false << false << false;
    QTest::newRow("client shadows") << true << false << false;
    QTest::newRow("subsurface") << false << true << false;
    QTest::newRow("cropped") << false << false << true;
}

// A layout change in the middle of a morph departs from the rect that is on the screen. The client is late here: it did
// not draw the size of any change yet, and its content must still fill the shown rect.
void Phase12EffectsTest::retargetedMorphKeepsTheShownContent()
{
    QFETCH(bool, shadows);
    QFETCH(bool, subsurface);
    QFETCH(bool, cropped);
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{makeOutputSpec(640, 480)};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-p12-retarget"));
    QVERIFY(!comp.outputs().ids().empty());

    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
    }
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    renderer.attachCompositor(comp);
    auto cleanup = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
        renderer.shutdown();
        comp.shutdown();
        gpu.shutdown();
    });
    renderer.onOutputAdded(comp.outputs().ids().front(), 640, 480);

    TestClient client;
    QVERIFY(client.connect(comp.display().socketName(), comp));
    const RectI content = shadows ? RectI{10, 6, 200, 150} : RectI{0, 0, 200, 150};
    const std::int32_t surfaceW = shadows ? 224 : 200;
    const std::int32_t surfaceH = shadows ? 176 : 150;
    TestToplevel win;
    if (shadows) {
        win.windowGeometry = content;
    }
    QVERIFY(win.map(client, comp, surfaceW, surfaceH, 0xFFCC3344u, /*requestSsd=*/false));
    QVERIFY(!comp.views().ids().empty());
    const ViewId vid = comp.views().ids().front();
    wl_surface* childSurface = nullptr;
    wl_subsurface* child = nullptr;
    ShmClientBuffer childBuf;
    if (subsurface) {
        QVERIFY(client.subcompositor != nullptr);
        childSurface = wl_compositor_create_surface(client.compositor);
        child = wl_subcompositor_get_subsurface(client.subcompositor, childSurface, win.surface);
        wl_subsurface_set_position(child, 10, 10);
        QVERIFY(childBuf.create(client.shm, 30, 20, 0xFFE02020u, WL_SHM_FORMAT_ARGB8888));
        wl_surface_attach(childSurface, childBuf.buffer, 0, 0);
        wl_surface_damage_buffer(childSurface, 0, 0, 30, 20);
        wl_surface_commit(childSurface);
        wl_surface_commit(win.surface);
        pumpWayland(client.display, comp, 6);
    }
    QVERIFY(comp.setViewGeometry(vid, RectI{40, 40, 200, 150}, /*interactive=*/false));
    QCOMPARE(renderer.renderFrame(comp, 0, true), std::uint32_t{1});

    EffectsConfig fx = comp.effectsConfig();
    fx.animationsEnabled = true;
    fx.layoutTransitionMs = 200;
    comp.setEffectsConfig(fx);
    std::uint64_t nowNs = 5'000'000'000ULL;
    comp.setClockOverrideNs(nowNs);
    QVERIFY(comp.setViewGeometry(vid, RectI{200, 160, 400, 300}, /*interactive=*/false));

    // The rect of the content in the snapshot. What is around it keeps its size. A copy holds the surface alone. A
    // composite also holds the whole captured frame, and a crop hides what is outside that frame.
    // What the crop showed at the last capture.
    RectI cropAtCapture = content;
    const auto contentRect = [&](const LayoutCrossfadeState& cf, const RectI& capturedFrame) {
        const bool composite = subsurface || cropped;
        const std::int32_t capturedW = composite ? std::max(surfaceW, capturedFrame.width) : surfaceW;
        const std::int32_t capturedH = composite ? std::max(surfaceH, capturedFrame.height) : surfaceH;
        const std::int32_t drawnW = cropped ? std::min(content.width, cropAtCapture.width) : content.width;
        const std::int32_t drawnH = cropped ? std::min(content.height, cropAtCapture.height) : content.height;
        const RectI canvas = cf.interpolatedCanvasRect();
        return RectI{canvas.x + content.x, canvas.y + content.y, canvas.width - (capturedW - drawnW),
                     canvas.height - (capturedH - drawnH)};
    };
    const auto near = [](const RectI& a, const RectI& b) {
        return std::abs(a.x - b.x) <= 1 && std::abs(a.y - b.y) <= 1 && std::abs(a.width - b.width) <= 1
            && std::abs(a.height - b.height) <= 1;
    };
    // The first change is in the middle of the path: the same morph goes on, and its end glides. The second change is
    // after the path and before the end of the glide: a new morph starts. The two rounds end at a small frame and at a
    // large one, because the capture of a late client is different there.
    std::uint64_t frame = 100;
    RectI capturedFrame{40, 40, 200, 150};
    const std::array<std::array<RectI, 2>, 2> rounds{
        {{RectI{20, 260, 100, 80}, RectI{300, 40, 300, 240}}, {RectI{200, 160, 400, 300}, RectI{20, 260, 100, 80}}}};
    for (const auto& [middle, next] : rounds) {
        nowNs += 60'000'000ULL;
        comp.setClockOverrideNs(nowNs);
        QCOMPARE(renderer.renderFrame(comp, frame++, true), std::uint32_t{1});
        const LayoutCrossfadeState* cf = comp.activeLayoutCrossfadeForView(vid);
        QVERIFY(cf != nullptr);
        const RectI start = cf->fromRect;
        const RectI shown = cf->interpolatedRect();
        const RectI shownContent = contentRect(*cf, capturedFrame);
        const float progress = cf->progress;
        QVERIFY(shown != cf->fromRect && shown != cf->toRect);
        QVERIFY(comp.setViewGeometry(vid, middle, /*interactive=*/false));
        QCOMPARE(renderer.renderFrame(comp, frame++, true), std::uint32_t{1});
        cf = comp.activeLayoutCrossfadeForView(vid);
        QVERIFY(cf != nullptr);
        QCOMPARE(cf->fromRect, start);
        QCOMPARE(cf->toRect, middle);
        QCOMPARE(cf->progress, progress);
        QCOMPARE(cf->interpolatedRect(), shown);
        QCOMPARE(contentRect(*cf, capturedFrame), shownContent);

        nowNs += 150'000'000ULL;
        comp.setClockOverrideNs(nowNs);
        QCOMPARE(renderer.renderFrame(comp, frame++, true), std::uint32_t{1});
        cf = comp.activeLayoutCrossfadeForView(vid);
        QVERIFY(cf != nullptr);
        QVERIFY(cf->pathDone && cf->gliding);
        const RectI late = cf->interpolatedRect();
        RectI lateContent = contentRect(*cf, capturedFrame);
        QVERIFY(late != middle);
        if (cropped) {
            comp.cropViewUntilLayoutCompletes(vid);
            // The new picture holds what the crop shows now, at the scale that the content has now.
            const double oldWidth = std::min(content.width, cropAtCapture.width);
            const double oldHeight = std::min(content.height, cropAtCapture.height);
            cropAtCapture.width = static_cast<std::int32_t>(std::lround(content.width / cf->liveShareX));
            cropAtCapture.height = static_cast<std::int32_t>(std::lround(content.height / cf->liveShareY));
            lateContent.width = static_cast<std::int32_t>(
                std::lround(lateContent.width * std::min(content.width, cropAtCapture.width) / oldWidth));
            lateContent.height = static_cast<std::int32_t>(
                std::lround(lateContent.height * std::min(content.height, cropAtCapture.height) / oldHeight));
        }
        capturedFrame = middle;
        QVERIFY(comp.setViewGeometry(vid, next, /*interactive=*/false));
        cf = comp.activeLayoutCrossfadeForView(vid);
        QVERIFY(cf != nullptr);
        QCOMPARE(cf->fromRect, late);
        QCOMPARE(cf->toRect, next);
        QCOMPARE(cf->interpolatedRect(), late);
        const RectI kept = contentRect(*cf, capturedFrame);
        QVERIFY2(near(kept, lateContent),
                 qPrintable(QStringLiteral("%1x%2 at %3,%4, and before %5x%6 at %7,%8")
                                .arg(kept.width)
                                .arg(kept.height)
                                .arg(kept.x)
                                .arg(kept.y)
                                .arg(lateContent.width)
                                .arg(lateContent.height)
                                .arg(lateContent.x)
                                .arg(lateContent.y)));
    }
    QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});

    if (child) {
        wl_subsurface_destroy(child);
        wl_surface_destroy(childSurface);
        childBuf.destroy();
    }
    win.destroy();
    client.disconnect();
}

// A client that misses a whole morph shows its content at its own size in the next frame. The morphs after that keep
// the content where it is, and do not stretch it over the frame.
void Phase12EffectsTest::morphOfAClientThatStaysLateKeepsItsContent()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{makeOutputSpec(640, 480)};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-p12-late"));
    QVERIFY(!comp.outputs().ids().empty());

    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
    }
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    renderer.attachCompositor(comp);
    auto cleanup = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
        renderer.shutdown();
        comp.shutdown();
        gpu.shutdown();
    });
    renderer.onOutputAdded(comp.outputs().ids().front(), 640, 480);

    TestClient client;
    QVERIFY(client.connect(comp.display().socketName(), comp));
    TestToplevel win;
    QVERIFY(win.map(client, comp, 200, 150, 0xFFCC3344u, /*requestSsd=*/false));
    QVERIFY(!comp.views().ids().empty());
    const ViewId vid = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(vid, RectI{40, 40, 200, 150}, /*interactive=*/false));
    QCOMPARE(renderer.renderFrame(comp, 0, true), std::uint32_t{1});

    EffectsConfig fx = comp.effectsConfig();
    fx.animationsEnabled = true;
    fx.layoutTransitionMs = 200;
    comp.setEffectsConfig(fx);
    comp.setClockOverrideNs(5'000'000'000ULL);
    QVERIFY(comp.setViewGeometry(vid, RectI{200, 160, 400, 300}, /*interactive=*/false));
    comp.setClockOverrideNs(5'300'000'000ULL);
    QCOMPARE(renderer.renderFrame(comp, 300, true), std::uint32_t{1});
    QVERIFY(comp.activeLayoutCrossfadeForView(vid) == nullptr);

    QVERIFY(comp.setViewGeometry(vid, RectI{20, 20, 600, 420}, /*interactive=*/false));
    const LayoutCrossfadeState* cf = comp.activeLayoutCrossfadeForView(vid);
    QVERIFY(cf != nullptr);
    QCOMPARE(cf->interpolatedCanvasRect(), (RectI{200, 160, 200, 150}));
    comp.setClockOverrideNs(5'360'000'000ULL);
    QCOMPARE(renderer.renderFrame(comp, 360, true), std::uint32_t{1});
    cf = comp.activeLayoutCrossfadeForView(vid);
    QVERIFY(cf != nullptr);
    const RectI shown = cf->interpolatedRect();
    const RectI canvas = cf->interpolatedCanvasRect();
    QVERIFY(shown != cf->fromRect && shown != cf->toRect);

    QVERIFY(comp.setViewGeometry(vid, RectI{300, 100, 220, 180}, /*interactive=*/false));
    QCOMPARE(renderer.renderFrame(comp, 361, true), std::uint32_t{1});
    cf = comp.activeLayoutCrossfadeForView(vid);
    QVERIFY(cf != nullptr);
    QCOMPARE(cf->interpolatedRect(), shown);
    QCOMPARE(cf->toRect, (RectI{300, 100, 220, 180}));
    const RectI kept = cf->interpolatedCanvasRect();
    QCOMPARE_LE(std::abs(kept.x - canvas.x), 1);
    QCOMPARE_LE(std::abs(kept.y - canvas.y), 1);
    QCOMPARE_LE(std::abs(kept.width - canvas.width), 1);
    QCOMPARE_LE(std::abs(kept.height - canvas.height), 1);
    QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});

    win.destroy();
    client.disconnect();
}

// Without an animation pack, the live window fades in on the rect of the morph. A second layout change then has no jump
// from the target back to that rect.
void Phase12EffectsTest::morphMovesTheLiveWindow()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{makeOutputSpec(640, 480)};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-p12-live"));
    QVERIFY(!comp.outputs().ids().empty());

    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
    }
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    renderer.attachCompositor(comp);
    auto cleanup = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
        renderer.shutdown();
        comp.shutdown();
        gpu.shutdown();
    });
    renderer.onOutputAdded(comp.outputs().ids().front(), 640, 480);

    TestClient client;
    QVERIFY(client.connect(comp.display().socketName(), comp));
    TestToplevel win;
    QVERIFY(win.map(client, comp, 200, 150, 0xFFCC3344u, /*requestSsd=*/false));
    QVERIFY(!comp.views().ids().empty());
    const ViewId vid = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(vid, RectI{40, 40, 200, 150}, /*interactive=*/false));
    QCOMPARE(renderer.renderFrame(comp, 0, true), std::uint32_t{1});

    EffectsConfig fx = comp.effectsConfig();
    fx.animationsEnabled = true;
    fx.layoutTransitionMs = 200;
    comp.setEffectsConfig(fx);
    comp.setClockOverrideNs(5'000'000'000ULL);
    QVERIFY(comp.setViewGeometry(vid, RectI{200, 160, 400, 300}, /*interactive=*/false));
    comp.setClockOverrideNs(5'060'000'000ULL);
    QCOMPARE(renderer.renderFrame(comp, 60, true), std::uint32_t{1});
    const LayoutCrossfadeState* const cf = comp.activeLayoutCrossfadeForView(vid);
    QVERIFY(cf != nullptr);
    const RectI shown = cf->interpolatedRect();
    QVERIFY(shown != cf->fromRect && shown != cf->toRect);

    OutputDamageRing::DamageList fullDmg;
    fullDmg.add(RectI{0, 0, 640, 480});
    OutputFramePlan plan(comp.frameArena().resource());
    buildOutputFramePlan(comp, comp.outputs().ids().front(), fullDmg, SoftwareCursorState{}, DebugRenderMode::None,
                         comp.backgroundColor(), comp.frameArena(), plan);
    const SurfaceId surface = comp.views().hot(vid)->surface;
    const auto draw = std::ranges::find_if(plan.draws, [surface](const QuadDrawItem& item) {
        return item.surface == surface && item.op == DrawOpKind::TexturedSurface;
    });
    QVERIFY(draw != plan.draws.end());
    // The client is late. Its content fills the shown frame, as the snapshot of it does.
    QCOMPARE(draw->dstPixels, shown);
    QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});

    win.destroy();
    client.disconnect();
}

// A spring moves the window past its target. The rect of the morph is the rect that the packs draw, so its position
// follows, and its size stays at the target.
void Phase12EffectsTest::morphPositionOvershoots()
{
    LayoutCrossfadeState cf;
    cf.active = true;
    cf.fromRect = RectI{0, 100, 200, 100};
    cf.toRect = RectI{1000, 100, 400, 300};
    QVERIFY(cf.applyProgress(1.02f, true));
    QCOMPARE(cf.interpolatedRect(), (RectI{1020, 100, 400, 300}));
    QCOMPARE(cf.liveMap(cf.toRect, cf.toRect).stretched(cf.toRect, true), cf.interpolatedRect());
    QVERIFY(cf.applyProgress(-0.02f, true));
    QCOMPARE(cf.interpolatedRect(), (RectI{-20, 100, 200, 100}));
}

// What is around the content (shadows, borders, buttons) moves with its edge of the window and does not stretch.
void Phase12EffectsTest::morphKeepsTheSizeOfShadowsAndButtons()
{
    LayoutCrossfadeState cf;
    cf.active = true;
    cf.fromRect = RectI{0, 100, 200, 100};
    cf.toRect = RectI{100, 100, 400, 300};
    QVERIFY(cf.applyProgress(0.0f, true));
    const RectI shown{0, 100, 200, 100};
    const MorphMap map = cf.liveMap(cf.toRect, cf.toRect);
    const auto moved = [](const MorphMap& m, const RectI& part, bool isContent) {
        const auto [dx, dy] = m.movementOf(part, isContent);
        return part.translated(dx, dy);
    };
    for (const bool isContent : {false, true}) {
        // The content and its shadows of 10, 6, 14 and 20.
        QCOMPARE(map.stretched(RectI{90, 94, 424, 326}, isContent), (RectI{-10, 94, 224, 126}));
        // The middle of the content stretches.
        QCOMPARE(map.stretched(RectI{200, 175, 200, 150}, isContent), (RectI{50, 125, 100, 50}));
    }
    // The title bar spans the window. The buttons keep their size and their distance from the nearest side.
    QCOMPARE(map.stretched(RectI{100, 70, 400, 30}, false), (RectI{0, 70, shown.width, 30}));
    QCOMPARE(moved(map, RectI{464, 71, 28, 28}, false), (RectI{164, 71, 28, 28}));
    QCOMPARE(moved(map, RectI{108, 71, 28, 28}, false), (RectI{8, 71, 28, 28}));
    // A menu that opens in the content stays at its point of the content.
    QCOMPARE(moved(map, RectI{200, 175, 300, 300}, true), (RectI{50, 125, 300, 300}));

    // The client committed a frame that is 8 pixels narrower than the target. The title bar still spans the window.
    const MorphMap narrower = cf.liveMap(RectI{100, 100, 392, 300}, RectI{0, 0, 392, 300});
    QCOMPARE(narrower.stretched(RectI{100, 70, 392, 30}, false), (RectI{0, 70, shown.width, 30}));

    // A late client drew twice the size of the target, with shadows of 10. The content takes the same share of the
    // shown frame, and the shadows keep their size.
    cf.liveShareX = cf.liveShareY = 2.0;
    const MorphMap late = cf.liveMap(cf.toRect, RectI{0, 0, 800, 600});
    QCOMPARE(late.stretched(RectI{90, 90, 820, 620}, true), (RectI{-10, 90, 420, 220}));
    // At the end, everything is where the scene has it.
    cf.progress = 1.0f;
    const MorphMap end = cf.liveMap(cf.toRect, RectI{0, 0, 800, 600});
    QCOMPARE(end.stretched(RectI{90, 90, 820, 620}, true), (RectI{90, 90, 820, 620}));
}

void Phase12EffectsTest::stretchedDrawKeepsItsMargins()
{
    const auto same = [](const RectI& rect) {
        return rect;
    };
    std::pmr::vector<QuadDrawItem> draws;
    QuadDrawItem item;
    item.cornerRadiiPx = {5, 6, 7, 8};
    appendStretchedDraw(draws, item, RectI{100, 50, 224, 126}, 424, 326, StretchMargins{10, 6, 14, 20}, same);
    QCOMPARE(draws.size(), std::size_t{9});
    std::int64_t area = 0;
    for (const QuadDrawItem& part : draws) {
        area += static_cast<std::int64_t>(part.dstPixels.width) * part.dstPixels.height;
    }
    QCOMPARE(area, std::int64_t{224} * 126);
    QCOMPARE(draws[0].dstPixels, (RectI{100, 50, 10, 6}));
    QCOMPARE(draws[4].dstPixels, (RectI{110, 56, 200, 100}));
    QCOMPARE(draws[8].dstPixels, (RectI{310, 156, 14, 20}));
    // One pixel of a shadow is still one pixel of the texture.
    QCOMPARE_LE(std::abs((draws[0].srcUv[2] - draws[0].srcUv[0]) * 424.0f - 10.0f), 0.01f);
    QCOMPARE_LE(std::abs((draws[8].srcUv[2] - draws[8].srcUv[0]) * 424.0f - 14.0f), 0.01f);
    QCOMPARE(draws[0].cornerRadiiPx, (std::array<std::uint16_t, 4>{5, 0, 0, 0}));
    QCOMPARE(draws[4].cornerRadiiPx, (std::array<std::uint16_t, 4>{0, 0, 0, 0}));
    QCOMPARE(draws[8].cornerRadiiPx, (std::array<std::uint16_t, 4>{0, 0, 7, 0}));

    // A title bar that has no room keeps its buttons at the right and cuts the title.
    draws.clear();
    appendStretchedDraw(draws, item, RectI{0, 0, 150, 30}, 400, 30, StretchMargins{300, 0, 100, 0}, same);
    QCOMPARE(draws.size(), std::size_t{2});
    QCOMPARE(draws[0].dstPixels, (RectI{0, 0, 50, 30}));
    QCOMPARE(draws[1].dstPixels, (RectI{50, 0, 100, 30}));
    QCOMPARE_LE(std::abs(draws[0].srcUv[2] * 400.0f - 50.0f), 0.01f);
    QCOMPARE_LE(std::abs(draws[1].srcUv[0] * 400.0f - 300.0f), 0.01f);

    // At a fractional scale, the parts share their edges: no gap and no overlap.
    draws.clear();
    const auto scaled = [](const RectI& rect) {
        const auto px = [](std::int64_t v) {
            return static_cast<std::int64_t>(std::lround(static_cast<double>(v) * 1.25));
        };
        return RectI::fromEdges(px(rect.x), px(rect.y), px(rect.right64()), px(rect.bottom64()));
    };
    const RectI dst{101, 51, 223, 125};
    appendStretchedDraw(draws, item, dst, 424, 326, StretchMargins{11, 7, 13, 19}, scaled);
    QCOMPARE(draws.size(), std::size_t{9});
    OutputDamageRing::DamageList rest;
    rest.add(scaled(dst));
    area = 0;
    for (const QuadDrawItem& part : draws) {
        area += static_cast<std::int64_t>(part.dstPixels.width) * part.dstPixels.height;
        rest.subtract(part.dstPixels);
    }
    QVERIFY(rest.isEmpty());
    QCOMPARE(area, static_cast<std::int64_t>(scaled(dst).width) * scaled(dst).height);

    // A draw of a part of the texture stays inside that part. The buffer transform goes to each part.
    draws.clear();
    QuadDrawItem partial = item;
    partial.srcUv = {0.25f, 0.5f, 0.75f, 1.0f};
    partial.bufferTransform = WL_OUTPUT_TRANSFORM_90;
    appendStretchedDraw(draws, partial, RectI{0, 0, 60, 60}, 100, 100, StretchMargins{10, 10, 10, 10}, same);
    QCOMPARE(draws.size(), std::size_t{9});
    QCOMPARE_LE(std::abs(draws[0].srcUv[0] - 0.25f) + std::abs(draws[0].srcUv[2] - 0.30f), 1e-5f);
    QCOMPARE_LE(std::abs(draws[8].srcUv[1] - 0.95f) + std::abs(draws[8].srcUv[3] - 1.0f), 1e-5f);
    QVERIFY(std::ranges::all_of(draws, [](const QuadDrawItem& part) {
        return part.bufferTransform == WL_OUTPUT_TRANSFORM_90;
    }));

    // No margin, or no stretch, is one draw.
    draws.clear();
    appendStretchedDraw(draws, item, RectI{0, 0, 150, 30}, 400, 30, StretchMargins{}, same);
    appendStretchedDraw(draws, item, RectI{0, 0, 400, 30}, 400, 30, StretchMargins{10, 0, 10, 0}, same);
    QCOMPARE(draws.size(), std::size_t{2});
}

// A window with client-side shadows sets its window geometry inside its buffer, so its surface reaches past its
// frame. The effects that draw or damage the surface use the surface, and the blur region stays surface-local.
void Phase12EffectsTest::windowGeometryEffectsCoverTheShadows()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{makeOutputSpec(640, 480)};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-p12-shadows"));
    QVERIFY(!comp.outputs().ids().empty());
    const OutputId outId = comp.outputs().ids().front();

    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
    }
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    renderer.attachCompositor(comp);
    auto cleanup = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
        renderer.shutdown();
        comp.shutdown();
        gpu.shutdown();
    });
    renderer.onOutputAdded(outId, 640, 480);

    EffectsConfig fx = comp.effectsConfig();
    fx.animationsEnabled = false;
    fx.wobblyEnabled = true;
    fx.blurEnabled = true;
    fx.blurRadiusPx = 12;
    fx.blurStrength = 1.0f;
    comp.setEffectsConfig(fx);

    TestClient client;
    QVERIFY(client.connect(comp.display().socketName(), comp));
    // Shadows of a different size on each side.
    constexpr std::int32_t kLeft = 10;
    constexpr std::int32_t kTop = 6;
    constexpr std::int32_t kRight = 14;
    constexpr std::int32_t kBottom = 20;
    constexpr std::int32_t kFrameW = 160;
    constexpr std::int32_t kFrameH = 100;
    TestToplevel win;
    win.windowGeometry = RectI{kLeft, kTop, kFrameW, kFrameH};
    QVERIFY(win.map(client, comp, kLeft + kFrameW + kRight, kTop + kFrameH + kBottom, 0x30080808u,
                    /*requestSsd=*/false, WL_SHM_FORMAT_ARGB8888));
    QVERIFY(!comp.views().ids().empty());
    const ViewId vid = comp.views().ids().front();
    const RectI frame{100, 80, kFrameW, kFrameH};
    QVERIFY(comp.setViewGeometry(vid, frame, /*interactive=*/false));
    QVERIFY(comp.setViewFloating(vid, true));
    pumpWayland(client.display, comp, 4);
    QCOMPARE(comp.views().hot(vid)->geometry, frame);
    const auto surfaceRectOf = [&](const RectI& f) {
        return RectI{f.x - kLeft, f.y - kTop, kLeft + f.width + kRight, kTop + f.height + kBottom};
    };
    QCOMPARE(comp.viewSurfaceRect(vid, frame), surfaceRectOf(frame));
    QCOMPARE(renderer.renderFrame(comp, 0, true), std::uint32_t{1});

#ifdef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
    // 1. The blur region is surface-local: a band at the top of the frame blurs exactly that band.
    QVERIFY(client.bgEffectMgr != nullptr);
    ext_background_effect_surface_v1* bg =
        ext_background_effect_manager_v1_get_background_effect(client.bgEffectMgr, win.surface);
    QVERIFY(bg != nullptr);
    wl_region* const band = wl_compositor_create_region(client.compositor);
    wl_region_add(band, kLeft, kTop, kFrameW, 20);
    ext_background_effect_surface_v1_set_blur_region(bg, band);
    wl_region_destroy(band);
    wl_surface_commit(win.surface);
    pumpWayland(client.display, comp, 6);
    {
        OutputDamageRing::DamageList fullDmg;
        fullDmg.add(RectI{0, 0, 640, 480});
        OutputFramePlan plan(comp.frameArena().resource());
        buildOutputFramePlan(comp, outId, fullDmg, SoftwareCursorState{}, DebugRenderMode::None, comp.backgroundColor(),
                             comp.frameArena(), plan);
        QCOMPARE(plan.blurClipRectsPx.size(), std::size_t{1});
        QCOMPARE(plan.blurClipRectsPx[0], (RectI{frame.x, frame.y, kFrameW, 20}));
    }
    // A region over the whole surface blurs behind the shadows too, until a crop clips the window at its frame.
    wl_region* const whole = wl_compositor_create_region(client.compositor);
    wl_region_add(whole, 0, 0, kLeft + kFrameW + kRight, kTop + kFrameH + kBottom);
    ext_background_effect_surface_v1_set_blur_region(bg, whole);
    wl_region_destroy(whole);
    wl_surface_commit(win.surface);
    pumpWayland(client.display, comp, 6);
    const auto planBlurRect = [&]() {
        OutputDamageRing::DamageList fullDmg;
        fullDmg.add(RectI{0, 0, 640, 480});
        OutputFramePlan plan(comp.frameArena().resource());
        buildOutputFramePlan(comp, outId, fullDmg, SoftwareCursorState{}, DebugRenderMode::None, comp.backgroundColor(),
                             comp.frameArena(), plan);
        return plan.blurClipRectsPx.size() == 1 ? plan.blurClipRectsPx[0] : RectI{};
    };
    QCOMPARE(planBlurRect(), surfaceRectOf(frame));
    comp.cropViewUntilLayoutCompletes(vid);
    QCOMPARE(planBlurRect(), frame);
    wl_surface_commit(win.surface);
    pumpWayland(client.display, comp, 6);
    QVERIFY(!comp.views().hot(vid)->croppedLateClient);
    QCOMPARE(planBlurRect(), surfaceRectOf(frame));
    ext_background_effect_surface_v1_destroy(bg);
    wl_surface_commit(win.surface);
    pumpWayland(client.display, comp, 4);
#endif

    // 2. A layout crossfade keeps the shadows of the snapshot around the frame while the frame morphs.
    fx.animationsEnabled = true;
    fx.layoutTransitionMs = 200;
    comp.setEffectsConfig(fx);
    QCOMPARE(renderer.renderFrame(comp, 16, true), std::uint32_t{1});
    comp.setClockOverrideNs(5'000'000'000ULL);
    const RectI target{300, 200, 200, 140};
    QVERIFY(comp.setViewGeometry(vid, target, /*interactive=*/false));
    const LayoutCrossfadeState* cf = comp.activeLayoutCrossfadeForView(vid);
    QVERIFY(cf != nullptr);
    QVERIFY(cf->snapshotTextureId != 0);
    QCOMPARE(cf->canvasLeft, kLeft);
    QCOMPARE(cf->canvasTop, kTop);
    QCOMPARE(cf->canvasRight, kRight);
    QCOMPARE(cf->canvasBottom, kBottom);
    const ViewHot* vh = comp.views().hot(vid);
    QVERIFY(vh != nullptr && vh->snapshotNode.isValid());
    QCOMPARE(comp.scene().globalGeometry(vh->snapshotNode), surfaceRectOf(frame));
    comp.setClockOverrideNs(5'050'000'000ULL);
    QCOMPARE(renderer.renderFrame(comp, 100), std::uint32_t{1});
    cf = comp.activeLayoutCrossfadeForView(vid);
    QVERIFY(cf != nullptr);
    QVERIFY(cf->progress > 0.1f && cf->progress < 0.95f);
    QCOMPARE(cf->interpolatedCanvasRect(), surfaceRectOf(cf->interpolatedRect()));
    {
        // The draws keep the shadows at their size around the shown rect, in the snapshot and in the live window.
        const RectI shown = cf->interpolatedRect();
        OutputDamageRing::DamageList fullDmg;
        fullDmg.add(RectI{0, 0, 640, 480});
        OutputFramePlan plan(comp.frameArena().resource());
        buildOutputFramePlan(comp, outId, fullDmg, SoftwareCursorState{}, DebugRenderMode::None, comp.backgroundColor(),
                             comp.frameArena(), plan);
        const auto draws = [&plan](DrawOpKind op, const RectI& dst) {
            return std::ranges::count_if(plan.draws, [&](const QuadDrawItem& item) {
                return item.op == op && item.dstPixels == dst;
            });
        };
        const RectI topLeftShadow{shown.x - kLeft, shown.y - kTop, kLeft, kTop};
        QCOMPARE(std::ranges::count(plan.draws, DrawOpKind::ExternalTexture, &QuadDrawItem::op), 9);
        QCOMPARE(draws(DrawOpKind::ExternalTexture, shown), 1);
        QCOMPARE(draws(DrawOpKind::ExternalTexture, topLeftShadow), 1);
        QCOMPARE(draws(DrawOpKind::TexturedSurface, topLeftShadow), 1);
    }
    QCOMPARE(comp.scene().globalGeometry(vh->snapshotNode), cf->interpolatedCanvasRect());
    comp.cancelLayoutCrossfade(vid);
    fx.animationsEnabled = false;
    comp.setEffectsConfig(fx);
    QVERIFY(comp.setViewGeometry(vid, frame, /*interactive=*/false));
    pumpWayland(client.display, comp, 4);

    // 3. The wobbly mesh warps the whole surface, so it rests on the surface and follows it.
    comp.setClockOverrideNs(6'000'000'000ULL);
    comp.injectPointerMotionAbsolute(10, frame.x + 20.0, frame.y + 20.0);
    QVERIFY(comp.beginInteractiveMove(vid, BTN_LEFT));
    comp.injectPointerMotionAbsolute(26, frame.x + 60.0, frame.y + 40.0);
    comp.setClockOverrideNs(6'016'000'000ULL);
    const WobblyMesh* mesh = comp.activeWobblyForView(vid);
    QVERIFY(mesh != nullptr);
    vh = comp.views().hot(vid);
    QVERIFY(vh->geometry != frame);
    QCOMPARE(mesh->targetGeometry, surfaceRectOf(vh->geometry));
    comp.endInteractiveGrab(false);
    QVERIFY(comp.setViewGeometry(vid, frame, /*interactive=*/false));
    pumpWayland(client.display, comp, 4);
    // A crop shows only the frame, but the mesh still holds the whole surface.
    comp.cropViewUntilLayoutCompletes(vid);
    QVERIFY(comp.views().hot(vid)->croppedLateClient);
    comp.setClockOverrideNs(7'000'000'000ULL);
    comp.injectPointerMotionAbsolute(40, frame.x + 20.0, frame.y + 20.0);
    QVERIFY(comp.beginInteractiveMove(vid, BTN_LEFT));
    mesh = comp.activeWobblyForView(vid);
    QVERIFY(mesh != nullptr);
    QCOMPARE(mesh->targetGeometry, surfaceRectOf(comp.views().hot(vid)->geometry));
    comp.endInteractiveGrab(false);
    wl_surface_commit(win.surface);
    pumpWayland(client.display, comp, 4);
    QVERIFY(!comp.views().hot(vid)->croppedLateClient);
    QVERIFY(comp.setViewGeometry(vid, frame, /*interactive=*/false));
    pumpWayland(client.display, comp, 4);

    // 4. Shading damages the shadows that disappear, and unshading the shadows that appear.
    OutputDamageRing* const ring = comp.outputDamageRing(outId);
    QVERIFY(ring != nullptr);
    const RectI surface = surfaceRectOf(frame);
    const RectI shadowPoints[] = {
        RectI{surface.x + 1, frame.y + 50, 1, 1},
        RectI{static_cast<std::int32_t>(surface.right64()) - 2, frame.y + 50, 1, 1},
        RectI{frame.x + 50, surface.y + 1, 1, 1},
        RectI{frame.x + 50, static_cast<std::int32_t>(surface.bottom64()) - 2, 1, 1},
    };
    for (const bool shade : {true, false}) {
        comp.runVisibilityAndDamage();
        ring->commitFrame(7);
        QVERIFY(!ring->hasCurrentDamage());
        QVERIFY(comp.setViewShaded(vid, shade));
        comp.runVisibilityAndDamage();
        for (const RectI& point : shadowPoints) {
            QVERIFY2(
                ring->currentDamage().intersects(point),
                qPrintable(QStringLiteral("shade %1: no damage at (%2, %3)").arg(shade).arg(point.x).arg(point.y)));
        }
    }

    win.destroy();
    pumpWayland(client.display, comp, 4);

    // 5. A window geometry that the main surface moves moves the whole tree. The old place of a subsurface outside
    // the main surface is damaged.
    QVERIFY(client.subcompositor != nullptr);
    TestToplevel tree;
    tree.windowGeometry = RectI{20, 30, 110, 50};
    wl_surface* const childSurface = wl_compositor_create_surface(client.compositor);
    QVERIFY(tree.map(client, comp, 100, 80, 0xFF2040E0u, /*requestSsd=*/false, WL_SHM_FORMAT_ARGB8888));
    wl_subsurface* const child = wl_subcompositor_get_subsurface(client.subcompositor, childSurface, tree.surface);
    wl_subsurface_set_position(child, 100, 40);
    ShmClientBuffer childBuf;
    QVERIFY(childBuf.create(client.shm, 30, 20, 0xFFE02020u, WL_SHM_FORMAT_ARGB8888));
    wl_surface_attach(childSurface, childBuf.buffer, 0, 0);
    wl_surface_damage_buffer(childSurface, 0, 0, 30, 20);
    wl_surface_commit(childSurface);
    xdg_surface_set_window_geometry(tree.xdgSurf, 20, 30, 110, 50);
    wl_surface_commit(tree.surface);
    pumpWayland(client.display, comp, 6);
    const ViewId treeView = comp.views().ids().back();
    const RectI treeFrame{300, 200, 110, 50};
    QVERIFY(comp.setViewGeometry(treeView, treeFrame, /*interactive=*/false));
    pumpWayland(client.display, comp, 4);
    QCOMPARE(comp.viewWindowGeometry(treeView), (RectI{20, 30, 110, 50}));
    comp.runVisibilityAndDamage();
    ring->commitFrame(7);
    QVERIFY(!ring->hasCurrentDamage());
    xdg_surface_set_window_geometry(tree.xdgSurf, 0, 0, 100, 80);
    wl_surface_commit(tree.surface);
    pumpWayland(client.display, comp, 6);
    QCOMPARE(comp.viewWindowGeometry(treeView), (RectI{0, 0, 100, 80}));
    comp.runVisibilityAndDamage();
    // The subsurface was at the frame + (80, 10); it is now at the frame + (100, 40), outside that point.
    const RectI oldChildPoint{treeFrame.x + 105, treeFrame.y + 20, 1, 1};
    QVERIFY2(ring->currentDamage().intersects(oldChildPoint), "the old place of the subsurface is not damaged");
    wl_subsurface_destroy(child);
    wl_surface_destroy(childSurface);
    childBuf.destroy();
    tree.destroy();
    pumpWayland(client.display, comp, 4);

#ifdef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
    // 6. A subsurface that moves the origin of the tree moves the blur of the main surface with it.
    TestToplevel bare;
    QVERIFY(bare.map(client, comp, 100, 80, 0x30080808u, /*requestSsd=*/false, WL_SHM_FORMAT_ARGB8888));
    const ViewId bareView = comp.views().ids().back();
    const RectI bareFrame{60, 300, 100, 80};
    QVERIFY(comp.setViewGeometry(bareView, bareFrame, /*interactive=*/false));
    QVERIFY(comp.setViewFloating(bareView, true));
    ext_background_effect_surface_v1* bareBg =
        ext_background_effect_manager_v1_get_background_effect(client.bgEffectMgr, bare.surface);
    wl_region* const bareRegion = wl_compositor_create_region(client.compositor);
    wl_region_add(bareRegion, 0, 0, 100, 80);
    ext_background_effect_surface_v1_set_blur_region(bareBg, bareRegion);
    wl_region_destroy(bareRegion);
    wl_surface_commit(bare.surface);
    pumpWayland(client.display, comp, 6);
    QCOMPARE(planBlurRect(), bareFrame);
    wl_surface* const leftSurface = wl_compositor_create_surface(client.compositor);
    wl_subsurface* const left = wl_subcompositor_get_subsurface(client.subcompositor, leftSurface, bare.surface);
    wl_subsurface_set_position(left, -10, -6);
    ShmClientBuffer leftBuf;
    QVERIFY(leftBuf.create(client.shm, 30, 20, 0xFFE02020u, WL_SHM_FORMAT_ARGB8888));
    wl_surface_attach(leftSurface, leftBuf.buffer, 0, 0);
    wl_surface_damage_buffer(leftSurface, 0, 0, 30, 20);
    wl_surface_commit(leftSurface);
    wl_surface_commit(bare.surface);
    pumpWayland(client.display, comp, 6);
    QCOMPARE(comp.viewWindowGeometry(bareView), (RectI{-10, -6, 110, 86}));
    const RectI barePlaced = comp.views().hot(bareView)->geometry;
    QCOMPARE(planBlurRect(), (RectI{barePlaced.x + 10, barePlaced.y + 6, 100, 80}));
    wl_subsurface_destroy(left);
    wl_surface_destroy(leftSurface);
    leftBuf.destroy();
    ext_background_effect_surface_v1_destroy(bareBg);
    bare.destroy();
    pumpWayland(client.display, comp, 4);
#endif

    // 7. A subsurface outside the main surface makes the frame larger than the surface texture. The draws of the
    // texture cover the surface rect only, so they do not stretch it over the frame.
    {
        TestToplevel wide;
        QVERIFY(wide.map(client, comp, 100, 80, 0x30080808u, /*requestSsd=*/false, WL_SHM_FORMAT_ARGB8888));
        const ViewId wideView = comp.views().ids().back();
        QVERIFY(comp.setViewGeometry(wideView, RectI{60, 300, 100, 80}, /*interactive=*/false));
        QVERIFY(comp.setViewFloating(wideView, true));
        wl_surface* const sideSurface = wl_compositor_create_surface(client.compositor);
        wl_subsurface* const side = wl_subcompositor_get_subsurface(client.subcompositor, sideSurface, wide.surface);
        wl_subsurface_set_position(side, -10, -6);
        ShmClientBuffer sideBuf;
        QVERIFY(sideBuf.create(client.shm, 30, 20, 0xFFE02020u, WL_SHM_FORMAT_ARGB8888));
        wl_surface_attach(sideSurface, sideBuf.buffer, 0, 0);
        wl_surface_damage_buffer(sideSurface, 0, 0, 30, 20);
        wl_surface_commit(sideSurface);
        wl_surface_commit(wide.surface);
        pumpWayland(client.display, comp, 6);
        QCOMPARE(comp.viewWindowGeometry(wideView), (RectI{-10, -6, 110, 86}));
        const RectI wideFrame = comp.views().hot(wideView)->geometry;
        const RectI wideSurface{wideFrame.x + 10, wideFrame.y + 6, 100, 80};

        // The wobbly mesh rests on the surface.
        comp.setClockOverrideNs(9'000'000'000ULL);
        comp.injectPointerMotionAbsolute(10, wideSurface.x + 20.0, wideSurface.y + 20.0);
        QVERIFY(comp.beginInteractiveMove(wideView, BTN_LEFT));
        comp.injectPointerMotionAbsolute(26, wideSurface.x + 60.0, wideSurface.y + 40.0);
        comp.setClockOverrideNs(9'016'000'000ULL);
        const WobblyMesh* const wideMesh = comp.activeWobblyForView(wideView);
        QVERIFY(wideMesh != nullptr);
        const RectI movedFrame = comp.views().hot(wideView)->geometry;
        QCOMPARE(wideMesh->targetGeometry, (RectI{movedFrame.x + 10, movedFrame.y + 6, 100, 80}));
        comp.endInteractiveGrab(false);
        QVERIFY(comp.setViewGeometry(wideView, wideFrame, /*interactive=*/false));

        // A snapshot of the main surface alone covers the surface inside the frame while the frame morphs.
        struct SurfaceSnapshots
        {
            std::uint64_t nextId = 7000;
        } snaps;
        renderer.detachCompositor(comp);
        comp.setSnapshotHooks(SnapshotHooks{
            &snaps,
            [](void* ud, ViewId) -> std::uint64_t {
                return static_cast<SurfaceSnapshots*>(ud)->nextId++;
            },
            [](void*, std::uint64_t) { },
            nullptr,
        });
        EffectsConfig morphFx = comp.effectsConfig();
        morphFx.animationsEnabled = true;
        morphFx.layoutTransitionMs = 200;
        comp.setEffectsConfig(morphFx);
        comp.setClockOverrideNs(10'000'000'000ULL);
        QVERIFY(comp.setViewGeometry(wideView, RectI{wideFrame.x + 40, wideFrame.y, 110, 86}, /*interactive=*/false));
        const LayoutCrossfadeState* const wideCf = comp.activeLayoutCrossfadeForView(wideView);
        QVERIFY(wideCf != nullptr);
        QCOMPARE(wideCf->canvasLeft, -10);
        QCOMPARE(wideCf->canvasTop, -6);
        QCOMPARE(wideCf->canvasRight, 0);
        QCOMPARE(wideCf->canvasBottom, 0);
        QCOMPARE(comp.scene().globalGeometry(comp.views().hot(wideView)->snapshotNode), wideSurface);
        comp.cancelLayoutCrossfade(wideView);
        morphFx.animationsEnabled = false;
        comp.setEffectsConfig(morphFx);
        comp.setSnapshotHooks(SnapshotHooks{});
        renderer.attachCompositor(comp);

        wl_subsurface_destroy(side);
        wl_surface_destroy(sideSurface);
        sideBuf.destroy();
        wide.destroy();
        pumpWayland(client.display, comp, 4);
    }

    QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
    client.disconnect();
}

void Phase12EffectsTest::shadingDoubleClickAndSsdCascade()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{makeOutputSpec(1280, 720)};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-p12-shade"));

    DecorationStyle style;
    style.enabled = true;
    style.titleBarHeight = 28;
    style.borderWidth = 2;
    comp.setDecorationStyle(style);

    TestClient client;
    QVERIFY(client.connect(comp.display().socketName(), comp));
    TestToplevel win1;
    QVERIFY(win1.map(client, comp, 400, 300, 0xFF3366AAu, /*requestSsd=*/true));
    TestToplevel win2;
    QVERIFY(win2.map(client, comp, 400, 300, 0xFFAA6633u, /*requestSsd=*/true));
    QCOMPARE(comp.views().size(), std::size_t{2});

    const ViewId v1 = comp.views().ids()[0];
    const ViewId v2 = comp.views().ids()[1];
    const ViewHot* vh1 = comp.views().hot(v1);
    const ViewHot* vh2 = comp.views().hot(v2);
    QVERIFY(vh1 && vh2);

    // 1. Newly mapped unplaced SSD windows must cascade inside usableArea below titleBarHeight (y >= tbH).
    QVERIFY2(vh1->geometry.x > 0 && vh1->geometry.y >= style.titleBarHeight,
             qPrintable(QStringLiteral("Expected cascaded v1, got (%1,%2)").arg(vh1->geometry.x).arg(vh1->geometry.y)));
    QVERIFY2(vh2->geometry.x > vh1->geometry.x && vh2->geometry.y > vh1->geometry.y,
             "Second SSD window must cascade offset from first");

    // 2. Double-clicking v2's title bar toggles window shading, when the user chose that.
    WindowBehaviorConfig behavior = comp.windowBehaviorConfig();
    behavior.titlebarDoubleClick = TitlebarAction::Shade;
    comp.setWindowBehaviorConfig(behavior);
    const double tbX = static_cast<double>(vh2->geometry.x + 80);
    const double tbY = static_cast<double>(vh2->geometry.y - 14);
    comp.injectPointerMotionAbsolute(100, tbX, tbY);
    comp.injectPointerButton(100, BTN_LEFT, true);
    comp.injectPointerButton(120, BTN_LEFT, false);
    QVERIFY(!comp.isViewShaded(v2));

    comp.injectPointerButton(250, BTN_LEFT, true);
    comp.injectPointerButton(270, BTN_LEFT, false);
    QVERIFY2(comp.isViewShaded(v2), "Double-clicking SSD title bar must shade the window");

    // While shaded, content node is disabled while title bar stays visible & hit-testable.
    const SurfaceHot* sh2 = comp.surfaces().hot(vh2->surface);
    QVERIFY(sh2 != nullptr);
    QVERIFY(!hasNodeFlag(comp.scene().hot(sh2->contentNode)->flags, NodeFlags::Enabled));
    QVERIFY(hasNodeFlag(comp.scene().hot(vh2->ssdTitleBarNode)->flags, NodeFlags::Enabled));

    ViewId hitV;
    QCOMPARE(comp.hitTestDecoration(tbX, tbY, hitV), DecorationHitPart::TitleBar);
    QCOMPARE(hitV, v2);

    // Unshading via API restores client content visibility.
    QVERIFY(comp.setViewShaded(v2, false));
    QVERIFY(!comp.isViewShaded(v2));
    QVERIFY(hasNodeFlag(comp.scene().hot(sh2->contentNode)->flags, NodeFlags::Enabled));

    win2.destroy();
    win1.destroy();
    client.disconnect();
    comp.shutdown();
}

void Phase12EffectsTest::tabGroupsVisibilityAndDissolve()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{makeOutputSpec(1024, 768)};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-p12-tabs"));

    TestClient client;
    QVERIFY(client.connect(comp.display().socketName(), comp));
    TestToplevel w1, w2;
    QVERIFY(w1.map(client, comp, 300, 200, 0xFF112233u));
    QVERIFY(w2.map(client, comp, 320, 240, 0xFF445566u));
    QCOMPARE(comp.views().size(), std::size_t{2});
    const ViewId v1 = comp.views().ids()[0];
    const ViewId v2 = comp.views().ids()[1];
    QVERIFY(comp.setViewGeometry(v1, RectI{50, 60, 300, 200}, false));

    const TabGroupId gid = comp.createTabGroup(v1);
    QVERIFY(gid.isValid());
    QVERIFY(comp.addViewToTabGroup(gid, v2));

    // Only active tab (v1) is visible, and v2 shares v1's geometry.
    QVERIFY(comp.isViewVisibleOnActiveWorkspace(v1));
    QVERIFY(!comp.isViewVisibleOnActiveWorkspace(v2));
    const RectI expectedTabGeom{50, 60, 300, 200};
    const ViewHot* vh2 = comp.views().hot(v2);
    QVERIFY(vh2 != nullptr);
    QCOMPARE(comp.viewFrameGeometry(v2), expectedTabGeom);

    // Cycle tab -> v2 becomes visible, v1 hidden.
    QVERIFY(comp.cycleTabInGroup(gid, 1));
    QVERIFY(!comp.isViewVisibleOnActiveWorkspace(v1));
    QVERIFY(comp.isViewVisibleOnActiveWorkspace(v2));

    // Removing v1 dissolves the 1-window group and restores both windows to visible.
    QVERIFY(comp.removeViewFromTabGroup(v1));
    QCOMPARE(comp.tabGroups().size(), std::size_t{0});
    QVERIFY(comp.isViewVisibleOnActiveWorkspace(v1));
    QVERIFY(comp.isViewVisibleOnActiveWorkspace(v2));

    w2.destroy();
    w1.destroy();
    client.disconnect();
    comp.shutdown();
}

void Phase12EffectsTest::workspaceStreamsOverviewAndSlide()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{makeOutputSpec(400, 300)};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-p12-streams"));
    QVERIFY(!comp.outputs().ids().empty());
    const OutputId outId = comp.outputs().ids().front();
    const WorkspaceId ws1 = comp.activeWorkspace();
    const WorkspaceId ws2 = comp.createWorkspace("Workspace 2");

    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
    }
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    renderer.attachCompositor(comp);
    auto cleanup = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
        renderer.shutdown();
        comp.shutdown();
        gpu.shutdown();
    });
    renderer.onOutputAdded(outId, 400, 300);

    TestClient client;
    QVERIFY(client.connect(comp.display().socketName(), comp));
    TestToplevel w1, w2;
    QVERIFY(w1.map(client, comp, 360, 260, 0xFFFF2222u, /*requestSsd=*/true)); // bright red on ws1
    QVERIFY(w2.map(client, comp, 360, 260, 0xFF22CC22u, /*requestSsd=*/true)); // bright green on ws2
    QCOMPARE(comp.views().size(), std::size_t{2});
    const ViewId v1 = comp.views().ids()[0];
    const ViewId v2 = comp.views().ids()[1];
    QVERIFY(comp.setViewGeometry(v1, RectI{20, 40, 360, 240}, false));
    QVERIFY(comp.setViewGeometry(v2, RectI{20, 40, 360, 240}, false));
    QVERIFY(comp.moveViewToWorkspace(v2, ws2));

    // 1. The overview renders the selected workspace at reduced offscreen zoom scale, with its SSD chrome.
    comp.setWorkspaceOverview(true);
    QVERIFY(comp.isWorkspaceStreamActive());
    const auto checkOverviewPlan = [&] {
        FramePlan ovPlan(comp.frameArena().resource());
        comp.buildWorkspaceStreamPlan(outId, comp.frameArena(), ovPlan);
        QCOMPARE(ovPlan.offscreenPasses.size(), std::size_t{1});
        QVERIFY2(ovPlan.offscreenPasses[0].pixelWidth < 400, "Overview offscreen pass must scale resolution by zoom");
        QVERIFY2(ovPlan.offscreenPasses[0].draws.size() >= 2,
                 "The large workspace must include SSD chrome draws alongside client surface");
    };
    checkOverviewPlan();

    const RectI picture = comp.overviewSections(outId).layout.picture;
    const int centerX = picture.x + picture.width / 2;
    const int centerY = picture.y + picture.height / 2;
    QImage ovImg;
    QVERIFY(renderer.captureOutput(comp, outId, ovImg));
    const QColor large = ovImg.pixelColor(centerX, centerY);
    QVERIFY2(large.red() > 180 && large.green() < 60,
             qPrintable(QStringLiteral("Expected red ws1, got r=%1 g=%2").arg(large.red()).arg(large.green())));

    // A press on the small card of ws2 shows ws2 large, with its SSD chrome.
    const RectI card = comp.overviewSections(outId).card(1);
    comp.injectPointerMotionAbsolute(5, card.x + card.width / 2.0, card.y + card.height / 2.0);
    comp.injectPointerButton(6, BTN_LEFT, true);
    comp.injectPointerButton(7, BTN_LEFT, false);
    QVERIFY(comp.isWorkspaceOverview());
    checkOverviewPlan();
    // A capture reads the last frame, so the new one comes first.
    QCOMPARE(renderer.renderFrame(comp, 8), std::uint32_t{1});
    QVERIFY(renderer.captureOutput(comp, outId, ovImg));
    const QColor other = ovImg.pixelColor(centerX, centerY);
    QVERIFY2(other.green() > 150 && other.red() < 60,
             qPrintable(QStringLiteral("Expected green ws2, got r=%1 g=%2").arg(other.red()).arg(other.green())));

    // A press on its window exits overview and activates ws2.
    comp.injectPointerMotionAbsolute(10, centerX, centerY);
    comp.injectPointerButton(10, BTN_LEFT, true);
    comp.injectPointerButton(20, BTN_LEFT, false);
    QVERIFY(!comp.isWorkspaceOverview());
    QCOMPARE(comp.activeWorkspace(), ws2);

    // 2. Animated workspace switch slide from ws2 -> ws1.
    EffectsConfig fx = comp.effectsConfig();
    fx.animationsEnabled = true;
    fx.workspaceSwitchMs = 200;
    comp.setEffectsConfig(fx);
    comp.setClockOverrideNs(9'000'000'000ULL);
    QVERIFY(comp.activateWorkspace(ws1));
    QVERIFY(comp.isWorkspaceStreamActive());
    comp.setClockOverrideNs(9'100'000'000ULL);
    QCOMPARE(renderer.renderFrame(comp, 100), std::uint32_t{1});
    comp.setClockOverrideNs(9'300'000'000ULL);
    QCOMPARE(renderer.renderFrame(comp, 300), std::uint32_t{1});
    QVERIFY(!comp.isWorkspaceStreamActive());

    w2.destroy();
    w1.destroy();
    client.disconnect();
}

void Phase12EffectsTest::effectsConfigAndIpcTarget()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    const QString cfgPath = env.dir.path() + QStringLiteral("/config/phosphor/config.json");
    QDir().mkpath(QFileInfo(cfgPath).absolutePath());
    {
        QFile f(cfgPath);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(kPhase12ConfigJson);
    }

    Compositor comp;
    std::vector<OutputSpec> specs{makeOutputSpec(800, 600)};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-p12-ipc"));

    PhosphorConfigManager cfgMgr(cfgPath);
    QVERIFY(cfgMgr.reload());
    cfgMgr.applyTo(comp);
    QCOMPARE(comp.effectsConfig().blurRadiusPx, std::uint16_t{18});
    QCOMPARE(comp.effectsConfig().wobblyEnabled, true);
    QCOMPARE(comp.effectsConfig().layoutTransitionMs, std::uint32_t{260});
    QCOMPARE(comp.effectsConfig().workspaceSwitchMs, std::uint32_t{300});
    QCOMPARE(comp.effectsConfig().windowAnimMs, std::uint32_t{140});

    PhosphorIpc::IpcRouter router;
    EffectsIpcTarget effectsIpc(&comp, &router);
    WindowsIpcTarget windowsIpc(&comp, nullptr, &router);
    QVERIFY(router.registerTarget(QStringLiteral("effects"), &effectsIpc));
    QVERIFY(router.registerTarget(QStringLiteral("windows"), &windowsIpc));
    const QString sockPath = env.runtimePath(QStringLiteral("phosphor-p12.sock"));
    QVERIFY(router.start(sockPath));

    QLocalSocket sub;
    sub.connectToServer(sockPath);
    QVERIFY(sub.waitForConnected(2000));
    sub.write("{\"id\":1,\"type\":\"subscribe\",\"target\":\"effects\",\"signal\":\"overviewChanged\"}\n");
    QVERIFY(sub.waitForBytesWritten(2000));
    QTRY_VERIFY(router.hasSubscribers(QStringLiteral("effects"), QStringLiteral("overviewChanged")));

    QSignalSpy overviewSpy(&effectsIpc, &EffectsIpcTarget::overviewChanged);
    const QVariantMap st1 = router.invoke(QStringLiteral("effects"), QStringLiteral("status"), {}).toMap();
    QCOMPARE(st1.value(QStringLiteral("blurRadiusPx")).toInt(), 18);
    QCOMPARE(st1.value(QStringLiteral("wobblyEnabled")).toBool(), true);

    QVERIFY(router.invoke(QStringLiteral("effects"), QStringLiteral("setOverview"), {true}).toBool());
    QCOMPARE(overviewSpy.count(), 1);
    QCOMPARE(overviewSpy.at(0).at(0).toBool(), true);
    QVERIFY(comp.isWorkspaceOverview());

    QVERIFY(router.invoke(QStringLiteral("effects"), QStringLiteral("setWobbly"), {false}).toBool());
    QVERIFY(!comp.effectsConfig().wobblyEnabled);

    QVERIFY(router.invoke(QStringLiteral("effects"), QStringLiteral("setBlur"), {true, 22, 0.75}).toBool());
    QCOMPARE(comp.effectsConfig().blurRadiusPx, std::uint16_t{22});

    QVERIFY(!router.invoke(QStringLiteral("effects"), QStringLiteral("toggleOverview"), {}).toBool());
    QVERIFY(!comp.isWorkspaceOverview());

    // Verify wire subscriber received overviewChanged events over the Unix socket.
    QByteArray payload;
    int overviewEventCount = 0;
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
            if (sub.bytesAvailable() > 0 || sub.waitForReadyRead(20)) {
                payload.append(sub.readAll());
            }
            overviewEventCount = 0;
            for (const QByteArray& line : payload.split('\n')) {
                if (line.trimmed().isEmpty()) {
                    continue;
                }
                const QJsonObject obj = QJsonDocument::fromJson(line).object();
                if (obj.value(QStringLiteral("type")).toString() == QLatin1String("event")
                    && obj.value(QStringLiteral("subscriptionId")).toInt() == 1) {
                    ++overviewEventCount;
                }
            }
            return overviewEventCount >= 2;
        }(),
        2000);

    // Map two windows and verify setShaded and the functions of the tab groups via IPC.
    TestClient client;
    QVERIFY(client.connect(comp.display().socketName(), comp));
    TestToplevel w1, w2;
    QVERIFY(w1.map(client, comp, 200, 150, 0xFF112233u));
    QVERIFY(w2.map(client, comp, 200, 150, 0xFF445566u));
    QCOMPARE(comp.views().size(), std::size_t{2});
    const ViewCold* vc1 = comp.views().cold(comp.views().ids()[0]);
    const ViewCold* vc2 = comp.views().cold(comp.views().ids()[1]);
    QVERIFY(vc1 && vc2);
    const QString id1 = QString::fromStdString(vc1->stableId);
    const QString id2 = QString::fromStdString(vc2->stableId);

    const QString windows = QStringLiteral("windows");
    QVERIFY(router.invoke(windows, QStringLiteral("setShaded"), {id1, true}).toBool());
    QVERIFY(comp.isViewShaded(comp.views().ids()[0]));
    QVERIFY(router.invoke(windows, QStringLiteral("setShaded"), {id1, false}).toBool());

    // A window without a group gets one from the first call.
    QVERIFY(router.invoke(windows, QStringLiteral("addToGroup"), {id1, id2}).toBool());
    QCOMPARE(router.invoke(windows, QStringLiteral("listGroups"), {}).toList().size(), 1);
    QVERIFY(router.invoke(windows, QStringLiteral("activateTab"), {id2}).toBool());
    QVERIFY(router.invoke(windows, QStringLiteral("removeFromGroup"), {id1}).toBool());
    QCOMPARE(router.invoke(windows, QStringLiteral("listGroups"), {}).toList().size(), 0);

    w2.destroy();
    w1.destroy();
    client.disconnect();
    sub.close();
    router.stop();
    router.unregisterTarget(QStringLiteral("windows"), &windowsIpc);
    router.unregisterTarget(QStringLiteral("effects"), &effectsIpc);
    comp.shutdown();
}

void Phase12EffectsTest::extBackgroundEffectProtocolAndXrgbBlur()
{
#ifndef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
    QSKIP("ext_background_effect_v1 protocol XML unavailable on this system");
#else
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{makeOutputSpec(256, 256)};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-p12-extbg"));
    QVERIFY(!comp.outputs().ids().empty());
    const OutputId outId = comp.outputs().ids().front();

    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
    }
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    renderer.attachCompositor(comp);
    auto cleanup = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
        renderer.shutdown();
        comp.shutdown();
        gpu.shutdown();
    });
    renderer.onOutputAdded(outId, 256, 256);

    // High-contrast vertical split in windows layer so live blur bleed across x=128 is unmistakable.
    comp.setBackgroundColor({0.0f, 0.0f, 0.0f, 1.0f});
    const NodeId rightHalf = comp.scene().createNode(NodeKind::Rect, comp.windowsLayerRoot(), "extbg-red-half");
    comp.scene().setGeometry(rightHalf, RectI{128, 0, 128, 256});
    comp.scene().setColor(rightHalf, {1.0f, 0.0f, 0.0f, 1.0f});
    comp.scene().setOpaque(rightHalf, true);

    TestClient client;
    QVERIFY(client.connect(comp.display().socketName(), comp));
    QVERIFY2(client.bgEffectMgr != nullptr, "Compositor must advertise ext_background_effect_manager_v1");
    QVERIFY(!client.bgCapabilitiesLog.empty());
    QCOMPARE(client.bgCapabilitiesLog.back(),
             static_cast<std::uint32_t>(EXT_BACKGROUND_EFFECT_MANAGER_V1_CAPABILITY_BLUR));

    // Toggle blur off -> manager must broadcast capabilities = 0; toggle back on -> CAPABILITY_BLUR.
    EffectsConfig fx = comp.effectsConfig();
    fx.blurEnabled = false;
    comp.setEffectsConfig(fx);
    pumpWayland(client.display, comp, 4);
    QCOMPARE(client.bgCapabilitiesLog.back(), std::uint32_t{0});

    fx.blurEnabled = true;
    fx.blurRadiusPx = 14;
    fx.blurStrength = 1.0f;
    comp.setEffectsConfig(fx);
    pumpWayland(client.display, comp, 4);
    QCOMPARE(client.bgCapabilitiesLog.back(),
             static_cast<std::uint32_t>(EXT_BACKGROUND_EFFECT_MANAGER_V1_CAPABILITY_BLUR));

    // Map an XRGB8888 surface whose X byte is 0x00 and set a blur region via ext_background_effect_v1.
    // The compositor must treat XRGB8888 as ignoreAlpha = true and render blur without discarding on X=0.
    TestToplevel win;
    QVERIFY(win.map(client, comp, 80, 120, 0x00000000u, /*requestSsd=*/false, WL_SHM_FORMAT_XRGB8888));
    QCOMPARE(comp.views().size(), std::size_t{1});
    const ViewId vid = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(vid, RectI{88, 68, 80, 120}, /*interactive=*/false));
    QVERIFY(comp.setViewFloating(vid, true));
    const ViewHot* vh = comp.views().hot(vid);
    QVERIFY(vh != nullptr);

    ext_background_effect_surface_v1* bgSurf =
        ext_background_effect_manager_v1_get_background_effect(client.bgEffectMgr, win.surface);
    QVERIFY(bgSurf != nullptr);
    auto bgSurfGuard = qScopeGuard([&]() {
        if (bgSurf) {
            ext_background_effect_surface_v1_destroy(bgSurf);
            bgSurf = nullptr;
        }
    });
    wl_region* blurReg = wl_compositor_create_region(client.compositor);
    wl_region_add(blurReg, 0, 0, 80, 120);
    ext_background_effect_surface_v1_set_blur_region(bgSurf, blurReg);
    wl_region_destroy(blurReg);
    wl_surface_commit(win.surface);
    pumpWayland(client.display, comp, 6);

    // Make the XRGB8888 surface semi-transparent via contentNode opacity (as wp_alpha_modifier_v1 does)
    // so occlusion culling keeps its backdrop blur visible while blur_composite.frag tests IgnoreAlpha on X=00.
    const SurfaceHot* sh = comp.surfaces().hot(vh->surface);
    QVERIFY(sh != nullptr);
    comp.scene().setOpacity(sh->contentNode, 0.5f);

    QVERIFY2(vh->blurNode.isValid(), "ext_background_effect_v1 blur region must attach blurNode");
    const NodeHot* blurNodeHot = comp.scene().hot(vh->blurNode);
    QVERIFY(blurNodeHot && hasNodeFlag(blurNodeHot->flags, NodeFlags::Enabled));

    // Verify blur renders cleanly on Vulkan AND bleeds red across x=128 despite XRGB8888 X=00.
    QImage xrgbImg;
    QVERIFY(renderer.captureOutput(comp, outId, xrgbImg));
    QVERIFY(renderer.stats().liveBlurDraws >= 1 || renderer.stats().staticBlurFastDraws >= 1);
    const QColor blurredLeft = xrgbImg.pixelColor(124, 128);
    QVERIFY2(blurredLeft.red() > 10,
             qPrintable(QStringLiteral("Expected XRGB8888 blur bleed across x=128, got r=%1").arg(blurredLeft.red())));

    // The client can blur a part of the window. The blur stays inside the corners of the whole frame.
    DecorationStyle style = comp.decorationStyle();
    style.enabled = true;
    style.titleBarHeight = 32;
    comp.setDecorationStyle(style);
    comp.setViewServerDecorations(vid, true);
    const auto clip = [&] {
        const NodeHot* const blur = comp.scene().hot(vh->blurNode);
        return blur->cutoutLocalGeometry.translated(blur->localGeometry.x, blur->localGeometry.y);
    };
    using Radii = std::array<std::uint16_t, 4>;
    const RectI frameBox{0, -32, sh->committed.surfaceWidth, sh->committed.surfaceHeight + 32};
    for (const RectI& rect : {RectI{0, 40, 80, 80}, RectI{5, 40, 50, 75}, RectI{0, 0, 80, 40}}) {
        wl_region* region = wl_compositor_create_region(client.compositor);
        wl_region_add(region, rect.x, rect.y, rect.width, rect.height);
        ext_background_effect_surface_v1_set_blur_region(bgSurf, region);
        wl_region_destroy(region);
        wl_surface_commit(win.surface);
        // The second radius is larger than the title bar, so it also rounds the top corners of the content.
        for (const std::uint16_t radius : {std::uint16_t{20}, std::uint16_t{40}}) {
            style.cornerRadii = {radius, radius, radius, radius};
            comp.setDecorationStyle(style);
            pumpWayland(client.display, comp, 6);
            blurNodeHot = comp.scene().hot(vh->blurNode);
            QVERIFY(blurNodeHot);
            QVERIFY(blurNodeHot->localGeometry == rect);
            QVERIFY(clip() == frameBox);
            const std::uint16_t top = radius > 32 ? radius : std::uint16_t{0};
            QVERIFY((blurNodeHot->cutoutCornerRadii == Radii{top, top, radius, radius}));
        }
    }
    // The frame can be larger than the content until the client draws in the new size.
    ViewHot* const larger = comp.views().hot(vid);
    const RectI frame = larger->geometry;
    larger->geometry.width += 60;
    larger->geometry.height += 60;
    comp.syncViewDecorations(vid);
    QVERIFY(clip() == frameBox);
    // The frame is smaller than the content of a client that is late, and it crops the content.
    larger->geometry.width = sh->committed.surfaceWidth - 30;
    larger->geometry.height = sh->committed.surfaceHeight - 5;
    larger->croppedLateClient = true;
    comp.syncViewDecorations(vid);
    QVERIFY((clip() == RectI{0, -32, larger->geometry.width, larger->geometry.height + 32}));
    larger->croppedLateClient = false;
    larger->geometry = frame;
    // Without round corners the blur has no box.
    style.cornerRadii = {0, 0, 0, 0};
    comp.setDecorationStyle(style);
    comp.syncViewDecorations(vid);
    QVERIFY(comp.scene().hot(vh->blurNode)->cutoutLocalGeometry.isEmpty());
    comp.setViewServerDecorations(vid, false);

    // Committing an out-of-bounds blur region must disable blur rather than falling back to full surface.
    wl_region* oobReg = wl_compositor_create_region(client.compositor);
    wl_region_add(oobReg, 500, 500, 40, 40);
    ext_background_effect_surface_v1_set_blur_region(bgSurf, oobReg);
    wl_region_destroy(oobReg);
    wl_surface_commit(win.surface);
    pumpWayland(client.display, comp, 6);

    blurNodeHot = comp.scene().hot(vh->blurNode);
    QVERIFY(blurNodeHot && !hasNodeFlag(blurNodeHot->flags, NodeFlags::Enabled));

    ext_background_effect_surface_v1_destroy(bgSurf);
    bgSurf = nullptr;
    win.destroy();
    client.disconnect();
#endif
}

/// A blur samples the pixels that the blur below it changed, so the damage grows with each one.
void Phase12EffectsTest::stackedLiveBlursTakeTheDamageOfTheOnesBelow()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());
    Compositor comp;
    std::vector<OutputSpec> specs{makeOutputSpec(256, 256)};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    const OutputId outId = comp.outputs().ids().front();
    BlurParams blur;
    blur.strength = 1.0f;
    blur.radiusPx = 8;
    const std::int32_t reach = blur.sampleExtentPx(1.0);
    const RectI damage{10, 100, 2, 2};
    const RectI lower{0, 0, damage.right() + reach + 20, 256};
    // The upper blur does not reach the damage, but it reaches the part of the lower one that changes.
    const RectI upper{damage.right() + reach + 5, 0, 150, 256};
    for (const RectI& area : {lower, upper}) {
        const NodeId node = comp.scene().createNode(NodeKind::Blur, comp.layerRoot(2), "blur");
        comp.scene().setGeometry(node, area);
        comp.scene().setBlurParams(node, blur);
    }
    OutputDamageRing::DamageList list;
    list.add(damage);
    FrameArena arena;
    OutputFramePlan plan(arena.resource());
    buildOutputFramePlan(comp, outId, list, SoftwareCursorState{}, DebugRenderMode::None, {0.0f, 0.0f, 0.0f, 1.0f},
                         arena, plan);
    std::int32_t right = 0;
    for (std::size_t i = 0; i < plan.fbDamageClipsPx.size(); ++i) {
        right = std::max(right, plan.fbDamageClipsPx[i].right());
    }
    QCOMPARE(right, damage.right() + 2 * reach);
    comp.shutdown();
}

void Phase12EffectsTest::aCropCutsTheWindowInsideTheOutput_data()
{
    QTest::addColumn<double>("scale");
    QTest::newRow("scale 1") << 1.0;
    QTest::newRow("scale 1.5") << 1.5;
}

/// The strip of a part of the screen scrolls a window over the part beside it. The window, its title bar and its shadow
/// end at the border between the parts, and a picture of the window alone has all of it.
void Phase12EffectsTest::aCropCutsTheWindowInsideTheOutput()
{
    QFETCH(const double, scale);
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());
    Compositor comp;
    OutputSpec spec = makeOutputSpec(384, 384);
    spec.scale = scale;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec})));
    const OutputId outId = comp.outputs().ids().front();
    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
    }
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    renderer.attachCompositor(comp);
    const auto cleanup = qScopeGuard([&]() {
        comp.setPlacementObserver(PlacementObserver{});
        renderer.detachCompositor(comp);
        renderer.shutdown();
        comp.shutdown();
        gpu.shutdown();
    });
    renderer.onOutputAdded(outId, 384, 384);
    comp.setBackgroundColor({0.0f, 0.0f, 1.0f, 1.0f});
    TestClient client;
    QVERIFY(client.connect(comp.display().socketName(), comp));
    TestToplevel win;
    QVERIFY(win.map(client, comp, 160, 120, 0xFFFF0000u, /*requestSsd=*/true));
    const ViewId view = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(view, RectI{50, 70, 160, 120}, /*interactive=*/false));
    pumpWayland(client.display, comp, 6);

    const RectI area = comp.outputs().hot(outId)->logicalGeometry;
    const std::int32_t border = 128;
    RectI crop{border, area.y, area.width - border, area.height};
    comp.setPlacementObserver(PlacementObserver{
        .userData = &crop,
        .viewCrop =
            [](void* data, ViewId) {
                return *static_cast<const RectI*>(data);
            },
    });
    std::uint32_t ts = 16;
    const auto picture = [&](QImage& image) {
        comp.applyCommits();
        ts += 16;
        return QTest::qWaitFor([&] {
                   return renderer.renderFrame(comp, ts, true) == 1;
               })
            && renderer.captureOutput(comp, outId, image);
    };
    const auto borderPx = static_cast<int>(std::lround(border * scale));
    const auto isBackground = [](const QColor& color) {
        return color.red() <= 1 && color.green() <= 1 && color.blue() >= 254;
    };
    const auto changedBesideTheBorder = [&](const QImage& image) {
        int changed = 0;
        for (int y = 0; y < image.height(); ++y) {
            for (int x = 0; x < borderPx; ++x) {
                changed += isBackground(image.pixelColor(x, y)) ? 0 : 1;
            }
        }
        return changed;
    };
    QImage cropped;
    QVERIFY(picture(cropped));
    QCOMPARE(changedBesideTheBorder(cropped), 0);
    const auto insideY = static_cast<int>(std::lround(130 * scale));
    const QColor inside = cropped.pixelColor(borderPx, insideY);
    QVERIFY2(inside.red() > 250 && inside.blue() < 5, qPrintable(inside.name()));

    // The other side of the border is the same as without a crop.
    crop = RectI{};
    QImage whole;
    QVERIFY(picture(whole));
    QVERIFY(changedBesideTheBorder(whole) > 1000);
    QCOMPARE(cropped.copy(borderPx, 0, 384 - borderPx, 384), whole.copy(borderPx, 0, 384 - borderPx, 384));

    crop = RectI{border, area.y, area.width - border, area.height};
    comp.applyCommits();
    FrameArena arena;
    auto entries = arena.makeVector<DrawListEntry>(16);
    comp.scene().flatten(comp.views().hot(view)->viewRootNode, area, entries);
    QVERIFY(!entries.empty());
    QVERIFY(std::ranges::all_of(entries, [](const DrawListEntry& entry) {
        return entry.crop.isEmpty();
    }));
}

/// The upper blur samples the lower one around the damage, so the lower one must be there with its own blur.
void Phase12EffectsTest::aPartialRepaintOfStackedBlursMatchesAFullOne()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());
    Compositor comp;
    std::vector<OutputSpec> specs{makeOutputSpec(256, 256)};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    const OutputId outId = comp.outputs().ids().front();
    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
    }
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    renderer.attachCompositor(comp);
    const auto cleanup = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
        renderer.shutdown();
        comp.shutdown();
        gpu.shutdown();
    });
    renderer.onOutputAdded(outId, 256, 256);
    comp.setBackgroundColor({1.0f, 0.0f, 0.0f, 1.0f});
    TestClient client;
    QVERIFY(client.connect(comp.display().socketName(), comp));
    TestToplevel win;
    QVERIFY(win.map(client, comp, 256, 256, 0xFFFF0000u, /*requestSsd=*/false));
    const ViewId view = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(view, RectI{0, 0, 256, 256}, /*interactive=*/false));
    pumpWayland(client.display, comp, 6);

    BlurParams blur;
    blur.strength = 1.0f;
    blur.radiusPx = 8;
    BlurParams gray = blur;
    gray.saturation = 0.0f;
    std::vector<NodeId> blurs;
    for (const BlurParams& params : {gray, blur}) {
        const NodeId node = comp.scene().createNode(NodeKind::Blur, comp.layerRoot(2), "blur");
        blurs.push_back(node);
        comp.scene().setGeometry(node, RectI{0, 0, 256, 256});
        comp.scene().setBlurParams(node, params);
        // Without a draw between them, the two would share one blur.
        const NodeId between = comp.scene().createNode(NodeKind::Rect, comp.layerRoot(2), "between");
        comp.scene().setGeometry(between, RectI{0, 0, 256, 256});
        comp.scene().setColor(between, {0.0f, 0.0f, 0.0f, 0.01f});
    }
    std::uint32_t ts = 16;
    // Two spots far from each other, such as a clock and a caret.
    const std::vector<RectI> spots{RectI{40, 20, 4, 4}, RectI{40, 230, 4, 4}};
    const auto paintSpots = [&](std::uint32_t color) {
        wl_surface_attach(win.surface, win.buf.buffer, 0, 0);
        for (const RectI& spot : spots) {
            for (int y = spot.y; y < spot.bottom(); ++y) {
                std::fill_n(win.buf.pixels + y * 256 + spot.x, spot.width, color);
            }
            wl_surface_damage_buffer(win.surface, spot.x, spot.y, spot.width, spot.height);
        }
        wl_surface_commit(win.surface);
        pumpWayland(client.display, comp, 6);
    };
    // A frame waits while the GPU still uses each buffer of the output.
    const auto rendered = [&](bool all) {
        ts += 16;
        return QTest::qWaitFor([&] {
            return renderer.renderFrame(comp, ts, all) == 1;
        });
    };
    for (int i = 0; i < 4; ++i) {
        QVERIFY(rendered(true));
    }
    // The damage of a frame goes back to the age of its buffer. After some small repaints, it has no
    // full frame. A change of the scene itself would repaint everything.
    for (int i = 0; i < 6; ++i) {
        paintSpots(i % 2 == 0 ? 0xFF0000FFu : 0xFFFFFFFFu);
        QVERIFY(rendered(false));
    }
    QImage partial;
    QVERIFY(renderer.captureOutput(comp, outId, partial));
    comp.damageGlobalRect(RectI{0, 0, 256, 256});
    QVERIFY(rendered(true));
    QImage full;
    QVERIFY(renderer.captureOutput(comp, outId, full));
    int worst = 0;
    for (int y = 0; y < 256; ++y) {
        for (int x = 0; x < 256; ++x) {
            const QColor a = partial.pixelColor(x, y);
            const QColor b = full.pixelColor(x, y);
            worst = std::max(
                {worst, std::abs(a.red() - b.red()), std::abs(a.green() - b.green()), std::abs(a.blue() - b.blue())});
        }
    }
    QVERIFY2(worst <= 2, qPrintable(QStringLiteral("The largest difference is %1").arg(worst)));

    {
        FrameArena arena;
        OutputFramePlan plan(arena.resource());
        OutputDamageRing::DamageList damage;
        damage.add(RectI{124, 124, 4, 4});
        buildOutputFramePlan(comp, outId, damage, SoftwareCursorState{}, DebugRenderMode::None, comp.backgroundColor(),
                             arena, plan);
        const std::int32_t reach = blur.sampleExtentPx(1.0);
        QCOMPARE(plan.fbDamageClipsPx.extents(), (RectI{124, 124, 4, 4}.outset(2 * reach)));
        // The upper blur needs one reach more, and the lower one that it samples there needs one more again.
        QCOMPARE(plan.renderDamagePx.extents(), (RectI{124, 124, 4, 4}.outset(4 * reach)));

        // The renderer puts the old pixels back in the padding, so it never touches the damage. With too many rects
        // for a list, the frame repaints everything.
        // A short reach keeps the rects apart, so there are many.
        for (const NodeId node : blurs) {
            BlurParams shortBlur = blur;
            shortBlur.radiusPx = 1;
            comp.scene().setBlurParams(node, shortBlur);
        }
        OutputDamageRing::DamageList many;
        for (std::int32_t n = 0; n < 16; ++n) {
            many.add(RectI{10 + (n % 4) * 62, 10 + (n / 4) * 62, 2, 2});
            OutputFramePlan next(arena.resource());
            buildOutputFramePlan(comp, outId, many, SoftwareCursorState{}, DebugRenderMode::None,
                                 comp.backgroundColor(), arena, next);
            for (const RectI& padding : next.blurPaddingPx) {
                QVERIFY(!next.fbDamageClipsPx.intersects(padding));
            }
            QCOMPARE(next.renderDamagePx.totalArea(),
                     next.fbDamageClipsPx.totalArea() + next.blurPaddingPx.totalArea());
        }
    }
}

/// Each frame asks only for the radius of what it draws. Two users with different radii share one cache.
void Phase12EffectsTest::theStaticBlurCacheServesASmallerRadius()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());
    Compositor comp;
    std::vector<OutputSpec> specs{makeOutputSpec(128, 128)};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    const OutputId outId = comp.outputs().ids().front();
    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
    }
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    renderer.attachCompositor(comp);
    const auto cleanup = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
        renderer.shutdown();
        comp.shutdown();
        gpu.shutdown();
    });
    renderer.onOutputAdded(outId, 128, 128);
    const NodeId node = comp.scene().createNode(NodeKind::Blur, comp.windowsLayerRoot(), "static-blur");
    comp.scene().setGeometry(node, RectI{0, 0, 64, 64});
    std::uint32_t ts = 16;
    const auto rebuildsWith = [&](std::uint16_t radiusPx) {
        BlurParams blur;
        blur.strength = 1.0f;
        blur.radiusPx = radiusPx;
        blur.optimizedStaticBackdrop = true;
        comp.scene().setBlurParams(node, blur);
        const std::uint64_t before = renderer.stats().staticBlurCacheRebuilds;
        (void)renderer.renderFrame(comp, ts += 16, /*forceRenderAll=*/true);
        return renderer.stats().staticBlurCacheRebuilds - before;
    };
    QCOMPARE(rebuildsWith(12), std::uint64_t{1});
    QCOMPARE(rebuildsWith(24), std::uint64_t{1});
    QCOMPARE(rebuildsWith(12), std::uint64_t{0});
    QCOMPARE(rebuildsWith(24), std::uint64_t{0});
    // A smaller radius in the settings makes the cache again, with that radius.
    EffectsConfig config = comp.effectsConfig();
    config.blurRadiusPx = 6;
    comp.setEffectsConfig(config);
    QCOMPARE(rebuildsWith(6), std::uint64_t{1});
    QCOMPARE(rebuildsWith(12), std::uint64_t{1});
    // So does a smaller scale of the output.
    QVERIFY(comp.setOutputScale(outId, 2.0));
    QCOMPARE(rebuildsWith(12), std::uint64_t{1});
    QVERIFY(comp.setOutputScale(outId, 1.0));
    QCOMPARE(rebuildsWith(12), std::uint64_t{1});
    QCOMPARE(rebuildsWith(24), std::uint64_t{1});
}

void Phase12EffectsTest::multiRectAndLiveLayerBackdropBlur()
{
#ifndef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
    QSKIP("ext_background_effect_v1 protocol XML unavailable on this system");
#else
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{makeOutputSpec(256, 256)};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-p12-multirect-blur"));
    QVERIFY(!comp.outputs().ids().empty());
    const OutputId outId = comp.outputs().ids().front();

    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
    }
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    renderer.attachCompositor(comp);
    auto cleanup = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
        renderer.shutdown();
        comp.shutdown();
        gpu.shutdown();
    });
    renderer.onOutputAdded(outId, 256, 256);

    EffectsConfig fx = comp.effectsConfig();
    fx.blurEnabled = true;
    fx.blurRadiusPx = 12;
    fx.blurStrength = 1.0f;
    comp.setEffectsConfig(fx);

    // Distinct dark static wallpaper in BACKGROUND layer (black).
    comp.setBackgroundColor({0.0f, 0.0f, 0.0f, 1.0f});

    // Live windows layer: left half bright green, right half bright red (high-contrast split at x=128).
    // If a TOP layer surface wrongly used optimizedStaticBackdrop, it would blur black wallpaper instead of green/red!
    const NodeId leftWin = comp.scene().createNode(NodeKind::Rect, comp.windowsLayerRoot(), "win-left-green");
    comp.scene().setGeometry(leftWin, RectI{0, 0, 128, 256});
    comp.scene().setColor(leftWin, {0.0f, 1.0f, 0.0f, 1.0f});
    comp.scene().setOpaque(leftWin, true);

    const NodeId rightWin = comp.scene().createNode(NodeKind::Rect, comp.windowsLayerRoot(), "win-right-red");
    comp.scene().setGeometry(rightWin, RectI{128, 0, 128, 256});
    comp.scene().setColor(rightWin, {1.0f, 0.0f, 0.0f, 1.0f});
    comp.scene().setOpaque(rightWin, true);

    TestClient client;
    QVERIFY(client.connect(comp.display().socketName(), comp));
    auto clientGuard = qScopeGuard([&]() {
        client.disconnect();
    });
    QVERIFY(client.bgEffectMgr != nullptr);
    QVERIFY(client.layerShell != nullptr);

    // 1. Map a full-screen translucent TOP layer surface with TWO disconnected blur rects:
    //    top band {0, 16, 256, 56} and bottom band {0, 184, 256, 56}, leaving middle gap {0, 72, 256, 112} unblurred.
    wl_surface* layerWlSurf = wl_compositor_create_surface(client.compositor);
    QVERIFY(layerWlSurf != nullptr);
    zwlr_layer_surface_v1* layerSurf = zwlr_layer_shell_v1_get_layer_surface(
        client.layerShell, layerWlSurf, nullptr, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "test-panel");
    QVERIFY(layerSurf != nullptr);
    struct LayerConfigureState
    {
        bool configured = false;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
    } layerCfg;
    static const zwlr_layer_surface_v1_listener kLayerListener = {
        [](void* d, zwlr_layer_surface_v1* ls, std::uint32_t serial, std::uint32_t w, std::uint32_t h) {
            auto* st = static_cast<LayerConfigureState*>(d);
            st->configured = true;
            st->width = w;
            st->height = h;
            zwlr_layer_surface_v1_ack_configure(ls, serial);
        },
        [](void*, zwlr_layer_surface_v1*) { },
    };
    zwlr_layer_surface_v1_add_listener(layerSurf, &kLayerListener, &layerCfg);
    zwlr_layer_surface_v1_set_size(layerSurf, 256, 256);
    zwlr_layer_surface_v1_set_anchor(layerSurf,
                                     ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM
                                         | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    wl_surface_commit(layerWlSurf);
    pumpWayland(client.display, comp, 6);
    QVERIFY(layerCfg.configured);

    ShmClientBuffer layerBuf;
    // Semi-transparent neutral tint (ARGB premultiplied: alpha 0x30, rgb 0x08) so backdrop dominates.
    QVERIFY(layerBuf.create(client.shm, 256, 256, 0x30080808u, WL_SHM_FORMAT_ARGB8888));
    wl_surface_attach(layerWlSurf, layerBuf.buffer, 0, 0);

    ext_background_effect_surface_v1* layerBg =
        ext_background_effect_manager_v1_get_background_effect(client.bgEffectMgr, layerWlSurf);
    QVERIFY(layerBg != nullptr);
    auto layerCleanup = qScopeGuard([&]() {
        if (layerBg) {
            ext_background_effect_surface_v1_destroy(layerBg);
            layerBg = nullptr;
        }
        if (layerSurf) {
            zwlr_layer_surface_v1_destroy(layerSurf);
            layerSurf = nullptr;
        }
        if (layerWlSurf) {
            wl_surface_destroy(layerWlSurf);
            layerWlSurf = nullptr;
        }
        layerBuf.destroy();
    });

    wl_region* multiReg = wl_compositor_create_region(client.compositor);
    wl_region_add(multiReg, 0, 16, 256, 56);
    wl_region_add(multiReg, 0, 184, 256, 56);
    ext_background_effect_surface_v1_set_blur_region(layerBg, multiReg);
    wl_region_destroy(multiReg);
    wl_surface_damage_buffer(layerWlSurf, 0, 0, 256, 256);
    wl_surface_commit(layerWlSurf);
    pumpWayland(client.display, comp, 6);

    // Inspect FramePlan: verify layer surface uses live backdrop blur (NOT optimizedStaticBackdrop)
    // and preserves both distinct blur clip rectangles (NOT collapsed into 1 bounding box).
    {
        FrameArena arena;
        OutputFramePlan fullPlan(arena.resource());
        OutputDamageRing::DamageList fullDmg;
        fullDmg.add(RectI{0, 0, 256, 256});
        buildOutputFramePlan(comp, outId, fullDmg, SoftwareCursorState{}, DebugRenderMode::None,
                             {0.0f, 0.0f, 0.0f, 1.0f}, arena, fullPlan);

        const QuadDrawItem* blurDraw = nullptr;
        for (const QuadDrawItem& item : fullPlan.draws) {
            if (item.op == DrawOpKind::BlurBackdrop) {
                blurDraw = &item;
                break;
            }
        }
        QVERIFY2(blurDraw != nullptr, "Expected a BlurBackdrop draw item for TOP layer surface");
        QVERIFY2(!blurDraw->blur.optimizedStaticBackdrop,
                 "TOP layer surface must blur live composited backdrop, not static wallpaper only");
        QCOMPARE(blurDraw->blurClipRectCount, std::uint32_t{2});
        const RectI clip0 = fullPlan.blurClipRectsPx[blurDraw->blurClipRectOffset + 0];
        const RectI clip1 = fullPlan.blurClipRectsPx[blurDraw->blurClipRectOffset + 1];
        QCOMPARE(clip0, (RectI{0, 16, 256, 56}));
        QCOMPARE(clip1, (RectI{0, 184, 256, 56}));
        QVERIFY(!clip0.intersects(clip1));

        // Partial damage strictly in the middle gap (farther than blur sample radius from both bands)
        // must NOT trigger blur damage expansion or emit a BlurBackdrop draw item!
        FrameArena gapArena;
        OutputFramePlan gapPlan(gapArena.resource());
        OutputDamageRing::DamageList gapDmg;
        gapDmg.add(RectI{112, 120, 32, 16});
        buildOutputFramePlan(comp, outId, gapDmg, SoftwareCursorState{}, DebugRenderMode::None,
                             {0.0f, 0.0f, 0.0f, 1.0f}, gapArena, gapPlan);
        bool sawBlurInGap = false;
        for (const QuadDrawItem& item : gapPlan.draws) {
            if (item.op == DrawOpKind::BlurBackdrop) {
                sawBlurInGap = true;
            }
        }
        QVERIFY2(!sawBlurInGap, "Damage strictly inside the unblurred gap must not emit BlurBackdrop");
    }

    // Full Vulkan GPU pixel test with validation enabled:
    QImage layerImg;
    QVERIFY(renderer.captureOutput(comp, outId, layerImg));
    QVERIFY2(renderer.stats().liveBlurDraws >= 1, "Layer surface backdrop blur must execute live blur pass");

    // Inside top blur band (y=44, just left of x=128 split): red from right window bleeds across split AND green is
    // present!
    const QColor topNearSplit = layerImg.pixelColor(124, 44);
    QVERIFY2(topNearSplit.red() > 20 && topNearSplit.green() > 40,
             qPrintable(QStringLiteral("Expected live window blur in top band at (124,44), got rgb=(%1,%2,%3)")
                            .arg(topNearSplit.red())
                            .arg(topNearSplit.green())
                            .arg(topNearSplit.blue())));

    // Inside bottom blur band (y=212, just left of x=128 split): red bleeds across split!
    const QColor botNearSplit = layerImg.pixelColor(124, 212);
    QVERIFY2(botNearSplit.red() > 20 && botNearSplit.green() > 40,
             qPrintable(QStringLiteral("Expected live window blur in bottom band at (124,212), got rgb=(%1,%2,%3)")
                            .arg(botNearSplit.red())
                            .arg(botNearSplit.green())
                            .arg(botNearSplit.blue())));

    // Inside the unblurred middle gap (y=128, just left of x=128 split): NO red bleed (sharp green + tiny neutral
    // tint)!
    const QColor gapLeft = layerImg.pixelColor(124, 128);
    const QColor gapRight = layerImg.pixelColor(131, 128);
    QVERIFY2(gapLeft.red() <= 12 && gapLeft.green() > 180,
             qPrintable(QStringLiteral("Gap between blur rects must stay unblurred at (124,128), got rgb=(%1,%2,%3)")
                            .arg(gapLeft.red())
                            .arg(gapLeft.green())
                            .arg(gapLeft.blue())));
    QVERIFY2(gapRight.green() <= 12 && gapRight.red() > 180,
             qPrintable(QStringLiteral("Gap between blur rects must stay unblurred at (131,128), got rgb=(%1,%2,%3)")
                            .arg(gapRight.red())
                            .arg(gapRight.green())
                            .arg(gapRight.blue())));

    // The overview and the desktop peek draw the same layer above their own picture, with the same blur.
    const auto clipsOf = [&](auto buildPlan) {
        FrameArena arena;
        FramePlan plan(arena.resource());
        (comp.*buildPlan)(outId, arena, plan);
        std::vector<RectI> clips;
        if (plan.outputPasses.size() == 1 && plan.outputPasses.front().hasLiveBlur) {
            const OutputFramePlan& pass = plan.outputPasses.front();
            for (std::size_t i = 0; i < pass.draws.size(); ++i) {
                const QuadDrawItem& item = pass.draws[i];
                // The blur is below its surface, and has the alpha of the surface as its mask.
                if (item.op == DrawOpKind::BlurBackdrop && item.buffer.isValid() && i + 1 < pass.draws.size()
                    && pass.draws[i + 1].surface == item.surface) {
                    clips.assign(pass.blurClipRectsPx.begin() + item.blurClipRectOffset,
                                 pass.blurClipRectsPx.begin() + item.blurClipRectOffset + item.blurClipRectCount);
                }
            }
        }
        return clips;
    };
    const std::vector<RectI> bands{RectI{0, 16, 256, 56}, RectI{0, 184, 256, 56}};
    const auto drewBlur = [&] {
        const std::uint64_t before = renderer.stats().liveBlurDraws;
        (void)renderer.renderFrame(comp, 1000, /*forceRenderAll=*/true);
        return renderer.stats().liveBlurDraws > before;
    };
    const EffectsConfig animated = comp.effectsConfig();
    EffectsConfig still = animated;
    still.animationsEnabled = false;
    comp.setEffectsConfig(still);
    comp.setWorkspaceOverview(true);
    QCOMPARE(clipsOf(&Compositor::buildWorkspaceStreamPlan), bands);
    QVERIFY(drewBlur());
    comp.setWorkspaceOverview(false);
    pumpWayland(client.display, comp, 6);
    comp.setDesktopPeek(true);
    QVERIFY(comp.isDesktopPeekActive());
    QCOMPARE(clipsOf(&Compositor::buildDesktopPeekPlan), bands);
    QVERIFY(drewBlur());
    comp.setDesktopPeek(false);
    QVERIFY(!comp.isDesktopPeekActive());
    // The scroll of a strip moves the windows only, so the layer above them keeps its blur too.
    StripScrollState scroll;
    scroll.output = outId;
    scroll.offsetLogicalPx = 20.0;
    scroll.active = true;
    comp.setOutputStripScrollState(outId, scroll);
    QCOMPARE(clipsOf(&Compositor::buildStripScrollPlan), bands);
    comp.clearOutputStripScrollState(outId);

    // A change of a layer below the windows also changes the blur around it.
    const auto damagedBy = [&](const RectI& change) {
        zwlr_layer_surface_v1_set_layer(layerSurf, ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM);
        wl_surface_commit(layerWlSurf);
        pumpWayland(client.display, comp, 6);
        OutputDamageRing* const ring = comp.outputDamageRing(outId);
        comp.runVisibilityAndDamage();
        ring->commitFrame(7);
        wl_surface_damage_buffer(layerWlSurf, change.x, change.y, change.width, change.height);
        wl_surface_commit(layerWlSurf);
        pumpWayland(client.display, comp, 6);
        comp.runVisibilityAndDamage();
        const RectI damage = ring->currentDamage().extents();
        zwlr_layer_surface_v1_set_layer(layerSurf, ZWLR_LAYER_SHELL_V1_LAYER_TOP);
        wl_surface_commit(layerWlSurf);
        pumpWayland(client.display, comp, 6);
        return damage;
    };
    const RectI change{120, 120, 10, 10};
    QCOMPARE(damagedBy(change), change.outset(blurReachLogical(blurParams(comp.effectsConfig()), 1.0)));

    // At a fractional scale, the clips are those of the usual picture. The edge
    // between the parts is at 31.25 pixels, so the nearest pixel is not the next one.
    QVERIFY(comp.setOutputScale(outId, 1.25));
    wl_region* const touching = wl_compositor_create_region(client.compositor);
    wl_region_add(touching, 0, 15, 101, 10);
    wl_region_add(touching, 0, 25, 60, 12);
    ext_background_effect_surface_v1_set_blur_region(layerBg, touching);
    wl_region_destroy(touching);
    wl_surface_commit(layerWlSurf);
    pumpWayland(client.display, comp, 6);
    comp.setDesktopPeek(true);
    const std::vector<RectI> peekClips = clipsOf(&Compositor::buildDesktopPeekPlan);
    comp.setDesktopPeek(false);
    QVERIFY(peekClips.size() >= 2);
    {
        FrameArena arena;
        OutputFramePlan usual(arena.resource());
        OutputDamageRing::DamageList all;
        all.add(comp.outputs().hot(outId)->logicalGeometry);
        buildOutputFramePlan(comp, outId, all, SoftwareCursorState{}, DebugRenderMode::None, {0.0f, 0.0f, 0.0f, 1.0f},
                             arena, usual);
        QCOMPARE(std::vector<RectI>(usual.blurClipRectsPx.begin(), usual.blurClipRectsPx.end()), peekClips);
    }
    QVERIFY(comp.setOutputScale(outId, 1.0));
    pumpWayland(client.display, comp, 6);
    comp.setEffectsConfig(animated);

    // 2. Overlapping rects in wl_region must be decomposed into pairwise-disjoint blurClipRectsPx (no double-blending).
    wl_region* overlapReg = wl_compositor_create_region(client.compositor);
    wl_region_add(overlapReg, 16, 16, 120, 48);
    wl_region_add(overlapReg, 80, 32, 120, 48);
    wl_region_add(overlapReg, 16, 184, 120, 48);
    ext_background_effect_surface_v1_set_blur_region(layerBg, overlapReg);
    wl_region_destroy(overlapReg);
    wl_surface_commit(layerWlSurf);
    pumpWayland(client.display, comp, 6);

    {
        FrameArena arena;
        OutputFramePlan ovPlan(arena.resource());
        OutputDamageRing::DamageList fullDmg;
        fullDmg.add(RectI{0, 0, 256, 256});
        buildOutputFramePlan(comp, outId, fullDmg, SoftwareCursorState{}, DebugRenderMode::None,
                             {0.0f, 0.0f, 0.0f, 1.0f}, arena, ovPlan);
        const QuadDrawItem* blurDraw = nullptr;
        for (const QuadDrawItem& item : ovPlan.draws) {
            if (item.op == DrawOpKind::BlurBackdrop) {
                blurDraw = &item;
                break;
            }
        }
        QVERIFY(blurDraw != nullptr);
        QVERIFY(blurDraw->blurClipRectCount >= 2);
        const std::size_t off = blurDraw->blurClipRectOffset;
        const std::size_t cnt = blurDraw->blurClipRectCount;
        for (std::size_t a = 0; a < cnt; ++a) {
            for (std::size_t b = a + 1; b < cnt; ++b) {
                QVERIFY2(!ovPlan.blurClipRectsPx[off + a].intersects(ovPlan.blurClipRectsPx[off + b]),
                         "blurClipRectsPx must be pairwise disjoint to avoid double-blending");
            }
        }
    }

    // Destroy layer surface before testing multi-rect blur on a floating toplevel window.
    ext_background_effect_surface_v1_destroy(layerBg);
    layerBg = nullptr;
    zwlr_layer_surface_v1_destroy(layerSurf);
    layerSurf = nullptr;
    wl_surface_destroy(layerWlSurf);
    layerWlSurf = nullptr;
    layerBuf.destroy();
    pumpWayland(client.display, comp, 6);

    // 3. Multi-rect blur on a floating xdg_toplevel window preserves distinct rects and keeps the gap sharp.
    TestToplevel win;
    QVERIFY(win.map(client, comp, 160, 200, 0x30080808u, /*requestSsd=*/false, WL_SHM_FORMAT_ARGB8888));
    QCOMPARE(comp.views().size(), std::size_t{1});
    const ViewId vid = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(vid, RectI{48, 28, 160, 200}, /*interactive=*/false));
    QVERIFY(comp.setViewFloating(vid, true));

    ext_background_effect_surface_v1* winBg =
        ext_background_effect_manager_v1_get_background_effect(client.bgEffectMgr, win.surface);
    QVERIFY(winBg != nullptr);
    wl_region* winReg = wl_compositor_create_region(client.compositor);
    wl_region_add(winReg, 0, 0, 160, 48);
    wl_region_add(winReg, 0, 152, 160, 48);
    ext_background_effect_surface_v1_set_blur_region(winBg, winReg);
    wl_region_destroy(winReg);
    wl_surface_commit(win.surface);
    pumpWayland(client.display, comp, 6);

    // A capture reads the last frame, which the plans above drew before the window came.
    (void)renderer.renderFrame(comp, 2000, /*forceRenderAll=*/true);
    QImage winImg;
    QVERIFY(renderer.captureOutput(comp, outId, winImg));
    const QColor winTopBlur = winImg.pixelColor(124, 52);
    const QColor winGap = winImg.pixelColor(124, 128);
    const QColor winBotBlur = winImg.pixelColor(124, 204);
    QVERIFY2(winTopBlur.red() > 20, "Floating window top blur rect must blur live backdrop");
    QVERIFY2(winBotBlur.red() > 20, "Floating window bottom blur rect must blur live backdrop");
    QVERIFY2(winGap.red() <= 12 && winGap.green() > 180, "Floating window gap between blur rects must stay unblurred");

    ext_background_effect_surface_v1_destroy(winBg);
    win.destroy();

    // 4. Regression: negative-coordinate output + untrusted INT32_MIN blur rect + ClipChildren ancestor origin.
    {
        Compositor negComp;
        OutputSpec negSpec = makeOutputSpec(256, 256);
        negSpec.x = -1920;
        negSpec.y = -1080;
        QVERIFY(
            negComp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{negSpec}), "phosphor-p12-neg-blur"));
        auto negGuard = qScopeGuard([&negComp]() {
            negComp.shutdown();
        });
        const OutputId negOutId = negComp.outputs().ids().front();

        EffectsConfig negFx = negComp.effectsConfig();
        negFx.blurEnabled = true;
        negFx.blurRadiusPx = 12;
        negFx.blurStrength = 1.0f;
        negComp.setEffectsConfig(negFx);

        TestClient negClient;
        QVERIFY(negClient.connect(negComp.display().socketName(), negComp));
        auto negClientGuard = qScopeGuard([&negClient]() {
            negClient.disconnect();
        });
        QVERIFY(negClient.bgEffectMgr != nullptr);

        TestToplevel negWin;
        QVERIFY(negWin.map(negClient, negComp, 160, 120, 0x30080808u, /*requestSsd=*/false, WL_SHM_FORMAT_ARGB8888));
        const ViewId negVid = negComp.views().ids().front();
        QVERIFY(negComp.setViewGeometry(negVid, RectI{-1880, -1040, 160, 120}, /*interactive=*/false));
        QVERIFY(negComp.setViewFloating(negVid, true));

        ext_background_effect_surface_v1* negBg =
            ext_background_effect_manager_v1_get_background_effect(negClient.bgEffectMgr, negWin.surface);
        QVERIFY(negBg != nullptr);
        wl_region* extremeReg = wl_compositor_create_region(negClient.compositor);
        // Untrusted extreme negative rect must never underflow onto the negative-coordinate output.
        wl_region_add(extremeReg, std::numeric_limits<std::int32_t>::min(), std::numeric_limits<std::int32_t>::min(),
                      1000, 1000);
        wl_region_add(extremeReg, 20, 10, 60, 40);
        wl_region_add(extremeReg, 100, 10, 40, 40);
        ext_background_effect_surface_v1_set_blur_region(negBg, extremeReg);
        wl_region_destroy(extremeReg);
        wl_surface_commit(negWin.surface);
        pumpWayland(negClient.display, negComp, 6);

        {
            FrameArena arena;
            OutputFramePlan negPlan(arena.resource());
            OutputDamageRing::DamageList fullDmg;
            fullDmg.add(RectI{-1920, -1080, 256, 256});
            buildOutputFramePlan(negComp, negOutId, fullDmg, SoftwareCursorState{}, DebugRenderMode::None,
                                 {0.0f, 0.0f, 0.0f, 1.0f}, arena, negPlan);
            const QuadDrawItem* blurDraw = nullptr;
            for (const QuadDrawItem& item : negPlan.draws) {
                if (item.op == DrawOpKind::BlurBackdrop) {
                    blurDraw = &item;
                    break;
                }
            }
            QVERIFY(blurDraw != nullptr);
            QCOMPARE(blurDraw->blurClipRectCount, std::uint32_t{2});
            // Window at (-1880, -1040) on output (-1920, -1080) -> local (40, 40).
            // Rects (20, 10, 60, 40) and (100, 10, 40, 40) map to output pixels (60, 50, 60, 40) and (140, 50, 40, 40).
            QCOMPARE(negPlan.blurClipRectsPx[blurDraw->blurClipRectOffset + 0], (RectI{60, 50, 60, 40}));
            QCOMPARE(negPlan.blurClipRectsPx[blurDraw->blurClipRectOffset + 1], (RectI{140, 50, 40, 40}));
        }

        // Clip the left half of the blur node via a ClipChildren ancestor; the unclipped rect on the right must stay
        // at x=140 (not shifted by the ancestor clip offset!).
        const ViewHot* negVh = negComp.views().hot(negVid);
        QVERIFY(negVh && negVh->viewRootNode.isValid());
        const NodeId clipParent = negComp.scene().createNode(NodeKind::Layer, negComp.windowsLayerRoot(), "blur-clip");
        negComp.scene().setGeometry(clipParent, RectI{-1820, -1080, 156, 256});
        negComp.scene().setClipChildren(clipParent, true);
        QVERIFY(negComp.scene().reparent(negVh->viewRootNode, clipParent));
        // View root was at (-1880, -1040); keep same global coordinates relative to clipParent (-1820, -1080).
        negComp.scene().setPosition(negVh->viewRootNode, -60, 40);

        {
            FrameArena arena;
            OutputFramePlan clippedPlan(arena.resource());
            OutputDamageRing::DamageList fullDmg;
            fullDmg.add(RectI{-1920, -1080, 256, 256});
            buildOutputFramePlan(negComp, negOutId, fullDmg, SoftwareCursorState{}, DebugRenderMode::None,
                                 {0.0f, 0.0f, 0.0f, 1.0f}, arena, clippedPlan);
            const QuadDrawItem* blurDraw = nullptr;
            for (const QuadDrawItem& item : clippedPlan.draws) {
                if (item.op == DrawOpKind::BlurBackdrop) {
                    blurDraw = &item;
                    break;
                }
            }
            QVERIFY(blurDraw != nullptr);
            // Clip starts at x=-1820 (output pixel x=100). First rect [60,120) clips to [100,120);
            // second rect [140,180) must remain exact at [140,180).
            QCOMPARE(blurDraw->blurClipRectCount, std::uint32_t{2});
            QCOMPARE(clippedPlan.blurClipRectsPx[blurDraw->blurClipRectOffset + 0], (RectI{100, 50, 20, 40}));
            QCOMPARE(clippedPlan.blurClipRectsPx[blurDraw->blurClipRectOffset + 1], (RectI{140, 50, 40, 40}));
        }

        ext_background_effect_surface_v1_destroy(negBg);
        negWin.destroy();
    }
#endif
}

void Phase12EffectsTest::sessionLockCancelsOverviewAndHidesWorkspaces()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{makeOutputSpec(320, 240)};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-p12-lock"));
    QVERIFY(!comp.outputs().ids().empty());
    const OutputId outId = comp.outputs().ids().front();

    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
    }
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    renderer.attachCompositor(comp);
    auto cleanup = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
        renderer.shutdown();
        comp.shutdown();
        gpu.shutdown();
    });
    renderer.onOutputAdded(outId, 320, 240);

    TestClient client;
    QVERIFY(client.connect(comp.display().socketName(), comp));
    QVERIFY(client.sessionLockMgr != nullptr);

    // Bright green user window on workspace 1, then activate workspace overview.
    TestToplevel win;
    QVERIFY(win.map(client, comp, 280, 200, 0xFF00FF00u));
    QCOMPARE(comp.views().size(), std::size_t{1});
    QVERIFY(comp.setViewGeometry(comp.views().ids().front(), RectI{20, 20, 280, 200}, false));
    comp.setWorkspaceOverview(true);
    QVERIFY(comp.isWorkspaceOverview());

    // Acquiring ext_session_lock_v1 MUST immediately cancel overview and refuse re-enabling it.
    struct LockState
    {
        bool locked = false;
        bool finished = false;
    } lockState;
    ext_session_lock_v1* lock = ext_session_lock_manager_v1_lock(client.sessionLockMgr);
    QVERIFY(lock != nullptr);
    auto lockGuard = qScopeGuard([&]() {
        if (lock) {
            ext_session_lock_v1_destroy(lock);
            lock = nullptr;
        }
    });
    static const ext_session_lock_v1_listener kLockListener{
        [](void* d, ext_session_lock_v1*) {
            static_cast<LockState*>(d)->locked = true;
        },
        [](void* d, ext_session_lock_v1*) {
            static_cast<LockState*>(d)->finished = true;
        },
    };
    ext_session_lock_v1_add_listener(lock, &kLockListener, &lockState);
    pumpWayland(client.display, comp, 8);
    QVERIFY(lockState.locked);
    QVERIFY(comp.isSessionLocked());
    QVERIFY(!comp.isWorkspaceOverview());
    QVERIFY(!comp.isWorkspaceStreamActive());

    // Attempting to enter overview while locked must be ignored.
    comp.setWorkspaceOverview(true);
    QVERIFY(!comp.isWorkspaceOverview());
    QVERIFY(!comp.isWorkspaceStreamActive());

    // Rendered frame while locked must NOT expose any bright green user window pixels.
    QImage lockedImg;
    QVERIFY(renderer.captureOutput(comp, outId, lockedImg));
    const QColor center = lockedImg.pixelColor(160, 120);
    QVERIFY2(center.green() < 20,
             qPrintable(QStringLiteral("User window leaked during session lock: g=%1").arg(center.green())));

    ext_session_lock_v1_unlock_and_destroy(lock);
    lock = nullptr;
    pumpWayland(client.display, comp, 6);
    QVERIFY(!comp.isSessionLocked());

    win.destroy();
    client.disconnect();
}

void Phase12EffectsTest::tabGroupReassignMultiOutputFractionalAndClamp()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    // 1. High wobbly stiffness must clamp safely to [0.02, 0.40] and settle without Inf/NaN.
    WobblyMesh clampedMesh;
    const RectI startGeom{100, 100, 200, 150};
    clampedMesh.init(ViewId{}, startGeom, 0.80f, 0.80f);
    QVERIFY(clampedMesh.stiffness <= 0.401f);
    clampedMesh.beginGrab(startGeom, 150.0, 120.0, 1'000'000'000ULL);
    clampedMesh.updateTarget(RectI{400, 260, 200, 150});
    clampedMesh.step(1'016'000'000ULL);
    clampedMesh.endGrab();
    std::uint64_t tNs = 1'032'000'000ULL;
    bool settled = false;
    for (int i = 0; i < 400; ++i) {
        if (!clampedMesh.step(tNs)) {
            settled = true;
            break;
        }
        tNs += 16'000'000ULL;
    }
    QVERIFY(settled && clampedMesh.isAtRest());
    for (std::size_t i = 0; i < clampedMesh.posX.size(); ++i) {
        QVERIFY(std::isfinite(clampedMesh.posX[i]));
        QVERIFY(std::isfinite(clampedMesh.posY[i]));
    }

    // 2. Two outputs of different sizes + fractional scale (1.5x) on second output.
    OutputSpec s1 = makeOutputSpec(320, 240);
    s1.name = "HEADLESS-1";
    OutputSpec s2 = makeOutputSpec(480, 360);
    s2.name = "HEADLESS-2";
    s2.x = 320;
    s2.scale = 1.5;

    Compositor comp;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{s1, s2}), "phosphor-p12-multi"));
    QCOMPARE(comp.outputs().size(), std::size_t{2});
    const OutputId out1 = comp.outputs().ids()[0];
    const OutputId out2 = comp.outputs().ids()[1];

    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
    }
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    renderer.attachCompositor(comp);
    auto cleanup = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
        renderer.shutdown();
        comp.shutdown();
        gpu.shutdown();
    });
    renderer.onOutputAdded(out1, 320, 240);
    renderer.onOutputAdded(out2, 480, 360);

    TestClient client;
    QVERIFY(client.connect(comp.display().socketName(), comp));
    TestToplevel w1, w2;
    QVERIFY(w1.map(client, comp, 140, 100, 0xFFDD4444u));
    QVERIFY(w2.map(client, comp, 160, 120, 0xFF4488DDu));
    QCOMPARE(comp.views().size(), std::size_t{2});
    const ViewId v1 = comp.views().ids()[0];
    const ViewId v2 = comp.views().ids()[1];

    // 3. Tab group reassignment across two groups (exercises SlotMap::erase swap-and-pop safety).
    const TabGroupId g1 = comp.createTabGroup(v1);
    const TabGroupId g2 = comp.createTabGroup(v2);
    QVERIFY(g1.isValid() && g2.isValid());
    QVERIFY(comp.addViewToTabGroup(g2, v1));
    QCOMPARE(comp.tabGroups().size(), std::size_t{1});
    const ViewHot* vh1 = comp.views().hot(v1);
    const ViewHot* vh2 = comp.views().hot(v2);
    QVERIFY(vh1 && vh2 && vh1->tabGroup == g2 && vh2->tabGroup == g2);
    QVERIFY(comp.removeViewFromTabGroup(v1));

    // 4. Fractional-scale (1.5x) live blur: fbDamageClipsPx and blurPaddingPx MUST be strictly disjoint!
    const NodeId fracBlur = comp.scene().createNode(NodeKind::Blur, comp.windowsLayerRoot(), "frac-live-blur");
    comp.scene().setGeometry(fracBlur, RectI{340, 20, 120, 120});
    BlurParams fbp;
    fbp.strength = 1.0f;
    fbp.radiusPx = 10;
    fbp.optimizedStaticBackdrop = false;
    comp.scene().setBlurParams(fracBlur, fbp);

    {
        OutputDamageRing::DamageList partialDmg;
        partialDmg.add(RectI{360, 40, 13, 13});
        OutputFramePlan fracPlan(comp.frameArena().resource());
        buildOutputFramePlan(comp, out2, partialDmg, SoftwareCursorState{}, DebugRenderMode::None,
                             comp.backgroundColor(), comp.frameArena(), fracPlan);
        QVERIFY(fracPlan.hasLiveBlur);
        QVERIFY(!fracPlan.fbDamageClipsPx.isEmpty());
        QVERIFY(!fracPlan.blurPaddingPx.isEmpty());
        for (std::size_t i = 0; i < fracPlan.fbDamageClipsPx.size(); ++i) {
            for (std::size_t j = 0; j < fracPlan.blurPaddingPx.size(); ++j) {
                QVERIFY2(!fracPlan.fbDamageClipsPx[i].intersects(fracPlan.blurPaddingPx[j]),
                         "fbDamageClipsPx and blurPaddingPx must stay strictly disjoint on fractional scales");
            }
        }
    }

    // 5. Multi-output workspace overview: unique offscreenTargetIds across both outputs and clean Vulkan submit.
    (void)comp.createWorkspace("Workspace 2");
    comp.setWorkspaceOverview(true);
    {
        FramePlan multiPlan(comp.frameArena().resource());
        comp.buildWorkspaceStreamPlan(out1, comp.frameArena(), multiPlan);
        comp.buildWorkspaceStreamPlan(out2, comp.frameArena(), multiPlan);
        QCOMPARE(multiPlan.outputPasses.size(), std::size_t{2});
        QCOMPARE(multiPlan.offscreenPasses.size(), std::size_t{2});
        for (std::size_t i = 0; i < multiPlan.offscreenPasses.size(); ++i) {
            for (std::size_t j = i + 1; j < multiPlan.offscreenPasses.size(); ++j) {
                QVERIFY2(multiPlan.offscreenPasses[i].targetId != multiPlan.offscreenPasses[j].targetId,
                         "Multi-output workspace streams must assign globally unique offscreenTargetIds");
            }
        }
    }
    QCOMPARE(renderer.renderFrame(comp, 32, true), std::uint32_t{2});
    comp.setWorkspaceOverview(false);

    w2.destroy();
    w1.destroy();
    client.disconnect();
}

void Phase12EffectsTest::closeGhostLifecycleAndDecoratedCapture()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(320, 240)}),
                      "phosphor-p12-close-ghost"));
    QCOMPARE(comp.outputs().size(), std::size_t{1});
    const OutputId outId = comp.outputs().ids().front();

    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
    }
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    renderer.attachCompositor(comp);
    comp.setObserver(CompositorObserver{
        &renderer,
        nullptr,
        nullptr,
        nullptr,
        [](void* ud, SurfaceId sid) {
            static_cast<Renderer*>(ud)->onSurfaceDestroyed(sid);
        },
    });
    auto cleanup = qScopeGuard([&]() {
        comp.setObserver(CompositorObserver{});
        renderer.detachCompositor(comp);
        renderer.shutdown();
        comp.shutdown();
        gpu.shutdown();
    });
    renderer.onOutputAdded(outId, 320, 240);

    EffectsConfig cfg = comp.effectsConfig();
    cfg.animationsEnabled = true;
    cfg.windowAnimMs = 200;
    comp.setEffectsConfig(cfg);

    DecorationStyle decStyle = comp.decorationStyle();
    decStyle.enabled = true;
    decStyle.titleBarHeight = 24;
    decStyle.activeTitleColor = {0.10f, 0.85f, 0.95f, 1.0f};
    decStyle.inactiveTitleColor = {0.10f, 0.85f, 0.95f, 1.0f};
    comp.setDecorationStyle(decStyle);

    TestClient client;
    QVERIFY(client.connect(comp.display().socketName(), comp));

    // 1. Decorated Wayland toplevel destroy spawns a composite close ghost (SSD + client pixels).
    TestToplevel win;
    QVERIFY(win.map(client, comp, 120, 80, 0xFFEE2222u));
    QCOMPARE(comp.views().size(), std::size_t{1});
    const ViewId vid = comp.views().ids().front();
    comp.setViewServerDecorations(vid, true);
    QVERIFY(comp.setViewGeometry(vid, RectI{80, 60, 120, 80}, /*interactive=*/false, /*forceConfigure=*/false,
                                 /*skipAnimation=*/true));
    // Settle open animation first so frame starts at full opacity.
    (void)comp.advanceEffects(comp.currentMonotonicNs() + 500'000'000ULL);
    QCOMPARE(renderer.renderFrame(comp, 16, true), std::uint32_t{1});

    const ViewHot* vhBefore = comp.views().hot(vid);
    QVERIFY(vhBefore && !vhBefore->ssdBounds.isEmpty());
    const RectI expectedCanvas = vhBefore->geometry.united(vhBefore->ssdBounds);

    win.destroy();
    pumpWayland(client.display, comp, 8);
    QCOMPARE(comp.views().size(), std::size_t{0});
    QCOMPARE(comp.ghostCount(), std::size_t{1});

    const GhostId gid = comp.ghosts().ids().front();
    const GhostHot* gh = comp.ghosts().hot(gid);
    QVERIFY(gh != nullptr);
    const NodeId ghostNode = gh->sceneNode;
    QVERIFY(comp.scene().isAlive(ghostNode));
    QCOMPARE(gh->kind, GhostKind::Close);
    QVERIFY(gh->isReversed);
    QVERIFY(gh->isCompositeTexture);
    QVERIFY(gh->snapshotTextureId != 0);
    QCOMPARE(gh->canvasRect, expectedCanvas);
    QVERIFY(gh->shaderTime() > 0.9f);

    // Ghost must be completely non-interactive under pointer hit-testing.
    double hitLx = 0.0;
    double hitLy = 0.0;
    ViewId hitView;
    const SurfaceId hitSurf = comp.surfaceAt(140.0, 100.0, hitLx, hitLy, &hitView);
    QVERIFY(!hitSurf.isValid());
    QVERIFY(!hitView.isValid());

    // Advance partway into the close leg and verify detached ghost pixels render cleanly even with 0 views.
    QVERIFY(comp.advanceEffects(gh->startTimeNs + 60'000'000ULL));
    QCOMPARE(comp.ghostCount(), std::size_t{1});
    gh = comp.ghosts().hot(gid);
    QVERIFY(gh && gh->shaderTime() > 0.05f && gh->shaderTime() < 0.95f);

    QImage midImg;
    QVERIFY(renderer.captureOutput(comp, outId, midImg));
    const QColor centerPx = midImg.pixelColor(140, 100);
    QVERIFY2(centerPx.red() > centerPx.blue() + 30,
             qPrintable(QStringLiteral("Expected close ghost red pixels at center, got r=%1 g=%2 b=%3")
                            .arg(centerPx.red())
                            .arg(centerPx.green())
                            .arg(centerPx.blue())));
    // Sample the left half of the titlebar (clear of the right-aligned window control buttons).
    const QColor titlePx = midImg.pixelColor(100, 48);
    QVERIFY2(titlePx.blue() > titlePx.red() + 20 && titlePx.green() > titlePx.red() + 20,
             qPrintable(QStringLiteral("Expected close ghost cyan SSD titlebar pixels at (100,48), got r=%1 g=%2 b=%3")
                            .arg(titlePx.red())
                            .arg(titlePx.green())
                            .arg(titlePx.blue())));

    // Advance past the duration so the ghost settles and releases its scene node and snapshot texture.
    QVERIFY(!comp.advanceEffects(gh->startTimeNs + 300'000'000ULL));
    QCOMPARE(comp.ghostCount(), std::size_t{0});
    QVERIFY(!comp.scene().isAlive(ghostNode));

    // 1b. Destroying wl_surface BEFORE xdg_toplevel with onSurfaceDestroyed wired still captures client pixels.
    // Use a separate TestClient because xdg_shell disconnects a client that destroys wl_surface before xdg_surface.
    {
        TestClient surfFirstClient;
        QVERIFY(surfFirstClient.connect(comp.display().socketName(), comp));
        TestToplevel winSurfFirst;
        QVERIFY(winSurfFirst.map(surfFirstClient, comp, 100, 80, 0xFFEE5511u));
        QCOMPARE(comp.views().size(), std::size_t{1});
        const ViewId sfVid = comp.views().ids().front();
        comp.setViewServerDecorations(sfVid, false);
        QVERIFY(comp.setViewGeometry(sfVid, RectI{50, 50, 100, 80}, false, false, true));
        (void)comp.advanceEffects(comp.currentMonotonicNs() + 500'000'000ULL);
        QCOMPARE(renderer.renderFrame(comp, 24, true), std::uint32_t{1});

        // Destroy wl_surface before xdg_toplevel (triggers destroySurface while onSurfaceDestroyed is active).
        wl_surface_destroy(winSurfFirst.surface);
        winSurfFirst.surface = nullptr;
        pumpWayland(surfFirstClient.display, comp, 6);
        QCOMPARE(comp.ghostCount(), std::size_t{1});
        QImage sfImg;
        QVERIFY(renderer.captureOutput(comp, outId, sfImg));
        const QColor sfPx = sfImg.pixelColor(100, 90);
        QVERIFY2(sfPx.red() > sfPx.blue() + 30,
                 qPrintable(QStringLiteral("Expected surface-first destroy ghost orange pixels, got r=%1 g=%2 b=%3")
                                .arg(sfPx.red())
                                .arg(sfPx.green())
                                .arg(sfPx.blue())));
        winSurfFirst.destroy();
        surfFirstClient.disconnect();
        pumpWayland(client.display, comp, 4);
        QCOMPARE(comp.ghostCount(), std::size_t{1});
        comp.destroyAllGhosts();
        QCOMPARE(comp.ghostCount(), std::size_t{0});
    }

    // 2. Undecorated null-buffer unmap takes the fast copy path, renders green ghost pixels, and never double-spawns.
    TestToplevel winNull;
    QVERIFY(winNull.map(client, comp, 100, 80, 0xFF22DD44u));
    QCOMPARE(comp.views().size(), std::size_t{1});
    const ViewId nullVid = comp.views().ids().front();
    comp.setViewServerDecorations(nullVid, false);
    QVERIFY(comp.setViewGeometry(nullVid, RectI{40, 40, 100, 80}, false, false, true));
    (void)comp.advanceEffects(comp.currentMonotonicNs() + 500'000'000ULL);
    QCOMPARE(renderer.renderFrame(comp, 32, true), std::uint32_t{1});
    wl_surface_attach(winNull.surface, nullptr, 0, 0);
    wl_surface_commit(winNull.surface);
    pumpWayland(client.display, comp, 6);
    QCOMPARE(comp.ghostCount(), std::size_t{1});
    const GhostId nullGid = comp.ghosts().ids().front();
    const GhostHot* nullGh = comp.ghosts().hot(nullGid);
    QVERIFY(nullGh != nullptr);
    QVERIFY(!nullGh->isCompositeTexture);
    QImage nullMidImg;
    QVERIFY(renderer.captureOutput(comp, outId, nullMidImg));
    const QColor greenPx = nullMidImg.pixelColor(90, 80);
    QVERIFY2(greenPx.green() > greenPx.red() + 30,
             qPrintable(QStringLiteral("Expected undecorated close ghost green pixels, got r=%1 g=%2 b=%3")
                            .arg(greenPx.red())
                            .arg(greenPx.green())
                            .arg(greenPx.blue())));
    winNull.destroy();
    pumpWayland(client.display, comp, 6);
    QCOMPARE(comp.ghostCount(), std::size_t{1});
    comp.destroyAllGhosts();
    QCOMPARE(comp.ghostCount(), std::size_t{0});

    // 3. XWayland view unmap spawns a close ghost (with mock snapshot hook verified for detach + release).
    struct MockSnapState
    {
        std::uint64_t nextId = 1000;
        int captures = 0;
        int releases = 0;
    } mockSnap;
    renderer.detachCompositor(comp);
    comp.setSnapshotHooks(SnapshotHooks{
        &mockSnap,
        nullptr,
        [](void* ud, std::uint64_t) {
            ++static_cast<MockSnapState*>(ud)->releases;
        },
        [](void* ud, ViewId, SnapshotCaptureFlags flags, SnapshotCaptureResult* out) -> bool {
            auto* st = static_cast<MockSnapState*>(ud);
            if (!out || !hasSnapshotCaptureFlag(flags, SnapshotCaptureFlags::Immediate)) {
                return false;
            }
            ++st->captures;
            out->textureId = st->nextId++;
            out->frameRect = RectI{20, 20, 100, 80};
            out->canvasRect = RectI{20, 20, 100, 80};
            out->isComposite = true;
            return true;
        },
    });
    const ViewId xwView =
        comp.createXwaylandView(SurfaceId{}, RectI{20, 20, 100, 80}, "XWaylandTest", "org.example.xw", ViewSizeHints{});
    QVERIFY(xwView.isValid());
    comp.setXwaylandViewMapped(xwView, true);
    comp.setXwaylandViewMapped(xwView, false);
    QCOMPARE(mockSnap.captures, 1);
    QCOMPARE(comp.ghostCount(), std::size_t{1});
    comp.destroyXwaylandView(xwView);
    QCOMPARE(comp.ghostCount(), std::size_t{1});
    comp.destroyAllGhosts();
    QCOMPARE(mockSnap.releases, 1);
    comp.setSnapshotHooks(SnapshotHooks{});
    renderer.attachCompositor(comp);

    client.disconnect();
}

void Phase12EffectsTest::minimizeUnminimizeAndIconRect()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(320, 240)}),
                      "phosphor-p12-minimize"));
    QCOMPARE(comp.outputs().size(), std::size_t{1});
    const OutputId outId = comp.outputs().ids().front();

    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
    }
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    renderer.attachCompositor(comp);
    auto cleanup = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
        renderer.shutdown();
        comp.shutdown();
        gpu.shutdown();
    });
    renderer.onOutputAdded(outId, 320, 240);

    EffectsConfig cfg = comp.effectsConfig();
    cfg.animationsEnabled = true;
    cfg.windowAnimMs = 200;
    comp.setEffectsConfig(cfg);

    TestClient client;
    QVERIFY(client.connect(comp.display().socketName(), comp));

    TestToplevel win;
    QVERIFY(win.map(client, comp, 120, 90, 0xFF3366EEu));
    QCOMPARE(comp.views().size(), std::size_t{1});
    const ViewId vid = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(vid, RectI{60, 40, 120, 90}, /*interactive=*/false, /*forceConfigure=*/false,
                                 /*skipAnimation=*/true));
    (void)comp.advanceEffects(comp.currentMonotonicNs() + 500'000'000ULL);
    QCOMPARE(renderer.renderFrame(comp, 16, true), std::uint32_t{1});

    // Fallback icon rect sits at the output bottom edge when iconGeometry is unset.
    const RectI fallbackIcon = comp.resolveMinimizeIconRect(vid);
    QVERIFY(!fallbackIcon.isEmpty());
    QCOMPARE(fallbackIcon.y + fallbackIcon.height, 240);

    // Explicit panel icon rect overrides fallback.
    const RectI customIcon{16, 224, 36, 12};
    QVERIFY(comp.setViewIconGeometry(vid, customIcon));
    QCOMPARE(comp.viewIconGeometry(vid), customIcon);
    QCOMPARE(comp.resolveMinimizeIconRect(vid), customIcon);

    // 1. Minimize spawns snapshot-backed GhostKind::Minimize with iIconRect populated.
    QVERIFY(comp.setViewMinimized(vid, true));
    QCOMPARE(comp.ghostCount(), std::size_t{1});
    const GhostId gid = comp.ghosts().ids().front();
    const GhostHot* gh = comp.ghosts().hot(gid);
    QVERIFY(gh != nullptr);
    QCOMPARE(gh->kind, GhostKind::Minimize);
    QCOMPARE(gh->sourceView, vid);
    QCOMPARE(gh->iconRect, customIcon);
    QVERIFY(gh->isReversed);
    QVERIFY(gh->snapshotTextureId != 0);

    // Minimized view & ghost are non-interactive.
    double hitLx = 0.0;
    double hitLy = 0.0;
    QVERIFY(!comp.surfaceAt(110.0, 80.0, hitLx, hitLy).isValid());

    // Advance partway into minimize and verify transformedBounds() moves toward customIcon.
    const RectI startBounds = gh->transformedBounds();
    QVERIFY(comp.advanceEffects(gh->startTimeNs + 80'000'000ULL));
    gh = comp.ghosts().hot(gid);
    QVERIFY(gh != nullptr);
    const RectI midBounds = gh->transformedBounds();
    QVERIFY(midBounds.y > startBounds.y);
    QVERIFY(midBounds.width < startBounds.width);

    // 2. Unminimizing mid-leg cancels the minimize ghost and starts a forward unminimize transform.
    QVERIFY(comp.setViewMinimized(vid, false));
    QCOMPARE(comp.ghostCount(), std::size_t{0});
    const Transform2DState* unminTr = comp.activeTransform2DForView(vid);
    QVERIFY(unminTr != nullptr);
    QCOMPARE(unminTr->kind, TransformAnimationKind::Unminimize);
    QCOMPARE(unminTr->iconRect, customIcon);
    QVERIFY(!unminTr->isReversed);
    QVERIFY(!comp.advanceEffects(unminTr->startTimeNs + 300'000'000ULL));
    QVERIFY(comp.activeTransform2DForView(vid) == nullptr);

    // 2b. A full minimize leg settles cleanly and releases its ghost.
    QVERIFY(comp.setViewMinimized(vid, true));
    QCOMPARE(comp.ghostCount(), std::size_t{1});
    const GhostHot* fullMinGh = comp.ghosts().hot(comp.ghosts().ids().front());
    QVERIFY(fullMinGh != nullptr);
    QVERIFY(!comp.advanceEffects(fullMinGh->startTimeNs + 300'000'000ULL));
    QCOMPARE(comp.ghostCount(), std::size_t{0});
    QVERIFY(comp.setViewMinimized(vid, false));
    (void)comp.advanceEffects(comp.currentMonotonicNs() + 500'000'000ULL);

    // 2c. The ghost has the crop of its window. It has the area of the output only for an icon outside that crop.
    RectI crop{0, 0, 160, 240};
    const auto endOfCrop = qScopeGuard([&] {
        comp.setPlacementObserver(PlacementObserver{});
    });
    comp.setPlacementObserver(PlacementObserver{
        .userData = &crop,
        .viewCrop =
            [](void* data, ViewId) {
                return *static_cast<const RectI*>(data);
            },
    });
    comp.applyCommits();
    const auto ghostCrop = [&] {
        return comp.ghosts().size() == 1
            ? comp.scene().cropOf(comp.ghosts().hot(comp.ghosts().ids().front())->sceneNode)
            : RectI{};
    };
    QVERIFY(comp.setViewMinimized(vid, true));
    QCOMPARE(ghostCrop(), crop);
    QVERIFY(comp.setViewMinimized(vid, false));
    (void)comp.advanceEffects(comp.currentMonotonicNs() + 500'000'000ULL);
    QVERIFY(comp.setViewIconGeometry(vid, RectI{200, 224, 36, 12}));
    comp.applyCommits();
    QVERIFY(comp.setViewMinimized(vid, true));
    QCOMPARE(ghostCrop(), comp.outputs().hot(outId)->logicalGeometry);
    QVERIFY(comp.setViewMinimized(vid, false));
    (void)comp.advanceEffects(comp.currentMonotonicNs() + 500'000'000ULL);
    comp.setPlacementObserver(PlacementObserver{});
    comp.applyCommits();

    // 3. Minimizing again and destroying mid-leg cancels the minimize ghost cleanly without double-spawning.
    QVERIFY(comp.setViewMinimized(vid, true));
    QCOMPARE(comp.ghostCount(), std::size_t{1});
    win.destroy();
    pumpWayland(client.display, comp, 8);
    QCOMPARE(comp.ghostCount(), std::size_t{0});

    // 4. Without SnapshotHooks, the paint-retained minimize fallback stays non-interactive during the leg and hides on
    // settle.
    renderer.detachCompositor(comp);
    TestToplevel winFallback;
    QVERIFY(winFallback.map(client, comp, 100, 80, 0xFFCC8822u));
    QCOMPARE(comp.views().size(), std::size_t{1});
    const ViewId fbVid = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(fbVid, RectI{40, 40, 100, 80}, false, false, true));
    (void)comp.advanceEffects(comp.currentMonotonicNs() + 500'000'000ULL);

    QVERIFY(comp.setViewMinimized(fbVid, true));
    QCOMPARE(comp.ghostCount(), std::size_t{0});
    QVERIFY(comp.hasActiveMinimizeTransform(fbVid));
    const ViewHot* fbVh = comp.views().hot(fbVid);
    QVERIFY(fbVh && comp.scene().hot(fbVh->viewRootNode));
    QVERIFY(hasNodeFlag(comp.scene().hot(fbVh->viewRootNode)->flags, NodeFlags::Enabled));
    QVERIFY(!comp.surfaceAt(80.0, 80.0, hitLx, hitLy).isValid());

    const Transform2DState* minTr = comp.activeTransform2DForView(fbVid);
    QVERIFY(minTr != nullptr);
    QCOMPARE(minTr->kind, TransformAnimationKind::Minimize);
    QVERIFY(minTr->isReversed);
    (void)comp.advanceEffects(minTr->startTimeNs + 300'000'000ULL);
    QVERIFY(!comp.hasActiveMinimizeTransform(fbVid));
    QVERIFY(!hasNodeFlag(comp.scene().hot(fbVh->viewRootNode)->flags, NodeFlags::Enabled));

    winFallback.destroy();
    pumpWayland(client.display, comp, 6);
    renderer.attachCompositor(comp);
    client.disconnect();
}

void Phase12EffectsTest::ghostCleanupOnOutputRemoveDisableAndDeviceLoss()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    OutputSpec s1 = makeOutputSpec(320, 240);
    s1.name = "HEADLESS-1";
    OutputSpec s2 = makeOutputSpec(320, 240);
    s2.name = "HEADLESS-2";
    s2.x = 320;

    Compositor comp;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{s1, s2}), "phosphor-p12-ghost-clean"));
    QCOMPARE(comp.outputs().size(), std::size_t{2});
    const OutputId out1 = comp.outputs().ids()[0];
    const OutputId out2 = comp.outputs().ids()[1];

    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
    }
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    renderer.attachCompositor(comp);
    auto cleanup = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
        renderer.shutdown();
        comp.shutdown();
        gpu.shutdown();
    });
    renderer.onOutputAdded(out1, 320, 240);
    renderer.onOutputAdded(out2, 320, 240);

    EffectsConfig cfg = comp.effectsConfig();
    cfg.animationsEnabled = true;
    cfg.windowAnimMs = 250;
    comp.setEffectsConfig(cfg);

    TestClient client;
    QVERIFY(client.connect(comp.display().socketName(), comp));

    // 1. Disabling animations destroys active ghosts immediately.
    {
        TestToplevel w;
        QVERIFY(w.map(client, comp, 100, 80, 0xFFAA33CCu));
        (void)comp.advanceEffects(comp.currentMonotonicNs() + 500'000'000ULL);
        QCOMPARE(renderer.renderFrame(comp, 16, true), std::uint32_t{2});
        w.destroy();
        pumpWayland(client.display, comp, 6);
        QCOMPARE(comp.ghostCount(), std::size_t{1});

        cfg.animationsEnabled = false;
        comp.setEffectsConfig(cfg);
        QCOMPARE(comp.ghostCount(), std::size_t{0});
        cfg.animationsEnabled = true;
        comp.setEffectsConfig(cfg);
    }

    // 2. Output removal cleans up only ghosts on the removed output and preserves ghosts on other outputs.
    {
        TestToplevel w1, w2;
        QVERIFY(w1.map(client, comp, 100, 80, 0xFF4488DDu));
        QVERIFY(w2.map(client, comp, 100, 80, 0xFF33BBAAu));
        QCOMPARE(comp.views().size(), std::size_t{2});
        const ViewId v1 = comp.views().ids()[0];
        const ViewId v2 = comp.views().ids()[1];
        QVERIFY(comp.moveViewToOutput(v1, out1));
        QVERIFY(comp.setViewGeometry(v1, RectI{20, 20, 100, 80}, false, false, true));
        QVERIFY(comp.moveViewToOutput(v2, out2));
        QVERIFY(comp.setViewGeometry(v2, RectI{340, 20, 100, 80}, false, false, true));
        (void)comp.advanceEffects(comp.currentMonotonicNs() + 500'000'000ULL);
        QCOMPARE(renderer.renderFrame(comp, 32, true), std::uint32_t{2});
        w1.destroy();
        w2.destroy();
        pumpWayland(client.display, comp, 8);
        QCOMPARE(comp.ghostCount(), std::size_t{2});

        renderer.onOutputRemoved(out2);
        QVERIFY(comp.removeOutput(out2));
        QCOMPARE(comp.ghostCount(), std::size_t{1});
        const GhostHot* surviving = comp.ghosts().hot(comp.ghosts().ids().front());
        QVERIFY(surviving && surviving->output == out1);
        comp.destroyAllGhosts();
        QCOMPARE(comp.ghostCount(), std::size_t{0});
    }

    // 2b. Workspace switch hides non-sticky ghosts on inactive workspaces and keeps sticky ghosts enabled.
    {
        const WorkspaceId ws1 = comp.activeWorkspace();
        const WorkspaceId ws2 = comp.createWorkspace("Workspace 2");
        QVERIFY(ws1.isValid() && ws2.isValid());
        TestToplevel wNormal, wSticky;
        QVERIFY(wNormal.map(client, comp, 80, 60, 0xFFAA4444u));
        QVERIFY(wSticky.map(client, comp, 80, 60, 0xFF44AA44u));
        QCOMPARE(comp.views().size(), std::size_t{2});
        const ViewId vSticky = comp.views().ids()[1];
        QVERIFY(comp.setViewSticky(vSticky, true));
        (void)comp.advanceEffects(comp.currentMonotonicNs() + 500'000'000ULL);
        QCOMPARE(renderer.renderFrame(comp, 40, true), std::uint32_t{1});
        wNormal.destroy();
        wSticky.destroy();
        pumpWayland(client.display, comp, 8);
        QCOMPARE(comp.ghostCount(), std::size_t{2});

        QVERIFY(comp.activateWorkspace(ws2));
        int enabledGhosts = 0;
        int disabledGhosts = 0;
        for (const GhostId gid : comp.ghosts().ids()) {
            const GhostHot* gh = comp.ghosts().hot(gid);
            QVERIFY(gh != nullptr);
            const NodeHot* nh = comp.scene().hot(gh->sceneNode);
            QVERIFY(nh != nullptr);
            if (gh->sticky) {
                QVERIFY(hasNodeFlag(nh->flags, NodeFlags::Enabled));
                ++enabledGhosts;
            } else {
                QVERIFY(!hasNodeFlag(nh->flags, NodeFlags::Enabled));
                ++disabledGhosts;
            }
        }
        QCOMPARE(enabledGhosts, 1);
        QCOMPARE(disabledGhosts, 1);
        QVERIFY(comp.activateWorkspace(ws1));
        comp.destroyAllGhosts();
    }

    // 3. GPU device-loss recovery releases all active ghosts and snapshots cleanly.
    {
        TestToplevel w;
        QVERIFY(w.map(client, comp, 100, 80, 0xFFDDAA22u));
        (void)comp.advanceEffects(comp.currentMonotonicNs() + 500'000'000ULL);
        QCOMPARE(renderer.renderFrame(comp, 48, true), std::uint32_t{1});
        w.destroy();
        pumpWayland(client.display, comp, 6);
        QCOMPARE(comp.ghostCount(), std::size_t{1});

        QVERIFY(renderer.recoverFromDeviceLoss(comp));
        QCOMPARE(comp.ghostCount(), std::size_t{0});
        QCOMPARE(renderer.renderFrame(comp, 64, true), std::uint32_t{1});
    }

    client.disconnect();
}

void Phase12EffectsTest::tier2dWindowBehaviorAndSvgDecorationTheme()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    // 1. Data-driven SVG decoration theme pack discovery, token resolution, traversal defense, and 9-slice
    // rasterization.
    {
        const QString themesRoot = env.dir.filePath(QStringLiteral("decorations"));
        const QString packDir = QDir(themesRoot).filePath(QStringLiteral("neon-frame"));
        QVERIFY(QDir().mkpath(packDir));

        auto writeFile = [](const QString& path, const QByteArray& data) {
            QFile f(path);
            if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                return false;
            }
            return f.write(data) == data.size();
        };

        QVERIFY(writeFile(QDir(packDir).filePath(QStringLiteral("titlebar-active.svg")),
                          QByteArrayLiteral("<svg xmlns='http://www.w3.org/2000/svg' width='64' height='42'>"
                                            "<rect width='64' height='42' fill='{{accent}}'/></svg>")));
        QVERIFY(writeFile(QDir(packDir).filePath(QStringLiteral("btn-close.svg")),
                          QByteArrayLiteral("<svg xmlns='http://www.w3.org/2000/svg' width='24' height='24'>"
                                            "<circle cx='12' cy='12' r='9' fill='{{danger}}'/></svg>")));
        QVERIFY(writeFile(QDir(packDir).filePath(QStringLiteral("manifest.json")), QByteArrayLiteral(R"json({
                "id": "neon-frame",
                "name": "Neon Frame",
                "description": "Test 9-slice SVG decoration pack",
                "titlebarSvg": "titlebar-active.svg",
                "nineSlice": {"left": 8, "top": 4, "right": 8, "bottom": 4},
                "buttons": {
                    "close": {"normal": "btn-close.svg"},
                    "pin": {"normal": "../escape.svg"}
                },
                "paletteDefaults": {"accent": "#ff00ff00", "danger": "#ffff2233"}
            })json")));

        const auto discovered = discoverDecorationThemePacks({themesRoot});
        QVERIFY(!discovered.empty());
        const auto loaded = loadDecorationThemePack(QStringLiteral("neon-frame"), {themesRoot});
        QVERIFY(loaded.has_value());
        QCOMPARE(loaded->id, QStringLiteral("neon-frame"));
        QCOMPARE(loaded->titlebarNineSlice.left, 8);
        QVERIFY(!loaded->titlebarActiveSvg.isEmpty());
        QVERIFY(loaded->buttons.contains(QStringLiteral("close")));
        // Path traversal asset ("../escape.svg") must be rejected and left empty.
        QVERIFY(!loaded->buttons.contains(QStringLiteral("pin"))
                || loaded->buttons.value(QStringLiteral("pin")).normal.isEmpty());

        DecorationStyle style{};
        style.accentColor = {1.0f, 0.0f, 0.0f, 1.0f}; // pure red accent
        style.themeFollowsPalette = true;
        style.leftButtons = {SsdButton::Pin, SsdButton::None, SsdButton::None, SsdButton::None, SsdButton::None};
        style.leftButtonCount = 1;
        style.rightButtons = {SsdButton::Shade, SsdButton::Close, SsdButton::None, SsdButton::None, SsdButton::None};
        style.rightButtonCount = 2;

        const QByteArray resolvedFollow =
            resolveDecorationThemeSvgTokens(loaded->titlebarActiveSvg, *loaded, style, 1.0f);
        QVERIFY(resolvedFollow.contains("#ff0000"));

        style.themeFollowsPalette = false;
        const QByteArray resolvedPackDefault =
            resolveDecorationThemeSvgTokens(loaded->titlebarActiveSvg, *loaded, style, 1.0f);
        QVERIFY(resolvedPackDefault.contains("#00ff00"));

        style.themeFollowsPalette = true;
        const QImage rendered =
            SsdChromeCache::rasterizeTitlebar(320, 42, 1.0, QStringLiteral("Demo"), QImage(), 1.0f, SsdButton::None,
                                              SsdButton::None, true, style, &(*loaded));
        QCOMPARE(rendered.width(), 320);
        QCOMPARE(rendered.height(), 42);
        // Center-bottom area away from title text should carry the resolved red accent fill from the SVG titlebar.
        const QColor sample = rendered.pixelColor(160, 38);
        QVERIFY2(sample.red() > 200 && sample.green() < 40,
                 qPrintable(QStringLiteral("Expected red SVG theme fill, got rgb(%1,%2,%3)")
                                .arg(sample.red())
                                .arg(sample.green())
                                .arg(sample.blue())));

        // Malformed SVG titlebar must fall back cleanly to solid activeTitleColor instead of staying transparent.
        DecorationThemePack brokenPack = *loaded;
        brokenPack.titlebarActiveSvg = QByteArrayLiteral("<not-valid-svg");
        style.activeTitleColor = {0.1f, 0.2f, 0.9f, 1.0f};
        const QImage fallbackRendered = SsdChromeCache::rasterizeTitlebar(
            320, 42, 1.0, QString(), QImage(), 1.0f, SsdButton::None, SsdButton::None, false, style, &brokenPack);
        const QColor fbSample = fallbackRendered.pixelColor(160, 21);
        QVERIFY2(fbSample.blue() > 200 && fbSample.alpha() == 255,
                 qPrintable(QStringLiteral("Expected opaque blue fallback fill, got rgba(%1,%2,%3,%4)")
                                .arg(fbSample.red())
                                .arg(fbSample.green())
                                .arg(fbSample.blue())
                                .arg(fbSample.alpha())));
    }

    // 2. Titlebar custom buttons (left Pin, right Shade), configurable middle-click/wheel actions,
    //    floating placement policies, resizeBorderPx, snapResistancePx, and inactive window dimming.
    Compositor comp;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(800, 600)}),
                      "phosphor-p12-tier2d"));
    auto shutdownGuard = qScopeGuard([&]() {
        comp.shutdown();
    });

    DecorationStyle style = comp.decorationStyle();
    style.leftButtons = {SsdButton::Pin, SsdButton::None, SsdButton::None, SsdButton::None, SsdButton::None};
    style.leftButtonCount = 1;
    style.rightButtons = {SsdButton::Shade, SsdButton::Close, SsdButton::None, SsdButton::None, SsdButton::None};
    style.rightButtonCount = 2;
    comp.setDecorationStyle(style);

    WindowBehaviorConfig winCfg{};
    winCfg.titlebarDoubleClick = TitlebarAction::Maximize;
    winCfg.titlebarMiddleClick = TitlebarAction::Minimize;
    winCfg.titlebarWheelUp = TitlebarAction::Shade;
    winCfg.titlebarWheelDown = TitlebarAction::Shade;
    winCfg.floatingPlacement = FloatingPlacementPolicy::Centered;
    winCfg.resizeBorderPx = 12;
    winCfg.snapResistancePx = 16;
    winCfg.inactiveDimStrength = 0.35f;
    winCfg.inactiveDimDurationMs = 100;
    comp.setWindowBehaviorConfig(winCfg);

    TestClient client;
    QVERIFY(client.connect(comp.display().socketName(), comp));

    // Centered floating placement: newly mapped 200x160 SSD window (+ 36px titlebar) lands centered in 800x600.
    TestToplevel w1;
    QVERIFY(w1.map(client, comp, 200, 160, 0xFF224488u, /*requestSsd=*/true));
    QCOMPARE(comp.views().size(), std::size_t{1});
    const ViewId v1 = comp.views().ids().front();
    const ViewHot* vh1 = comp.views().hot(v1);
    QVERIFY(vh1 != nullptr);
    QCOMPARE(vh1->geometry.x, 300);
    const std::int32_t expectedFrameTopY = (600 - (160 + style.resolvedTitleBarHeight())) / 2;
    QCOMPARE(vh1->geometry.y, expectedFrameTopY + style.resolvedTitleBarHeight());

    // Hit-test custom left Pin button, right Shade button, and 12px outside resize border.
    const std::int32_t tbH = style.resolvedTitleBarHeight();
    std::int32_t titleLeft = 0;
    std::int32_t titleRight = 0;
    const auto layout = computeSsdButtonLayout(vh1->geometry.width, tbH, style, titleLeft, titleRight);
    const std::int32_t titlebarTopY = vh1->geometry.y - tbH;
    QVERIFY(layout.size() >= 3);
    const double pinCx = vh1->geometry.x + layout[0].localRect.x + layout[0].localRect.width * 0.5;
    const double pinCy = titlebarTopY + layout[0].localRect.y + layout[0].localRect.height * 0.5;
    ViewId hitView;
    QCOMPARE(comp.hitTestDecoration(pinCx, pinCy, hitView), DecorationHitPart::ButtonPin);
    QCOMPARE(hitView, v1);

    const double shadeCx = vh1->geometry.x + layout[1].localRect.x + layout[1].localRect.width * 0.5;
    const double shadeCy = titlebarTopY + layout[1].localRect.y + layout[1].localRect.height * 0.5;
    QCOMPARE(comp.hitTestDecoration(shadeCx, shadeCy, hitView), DecorationHitPart::ButtonShade);
    QCOMPARE(hitView, v1);

    // Resize border 10px outside left edge (within resizeBorderPx=12).
    QCOMPARE(comp.hitTestDecoration(vh1->geometry.x - 10.0, vh1->geometry.y + 80.0, hitView),
             DecorationHitPart::ResizeLeft);
    QCOMPARE(hitView, v1);

    // Click left Pin button -> toggles sticky.
    comp.injectPointerMotionAbsolute(100, pinCx, pinCy);
    comp.injectPointerButton(101, BTN_LEFT, true);
    comp.injectPointerButton(102, BTN_LEFT, false);
    QCOMPARE(comp.views().hot(v1)->sticky, true);

    // Click right Shade button -> toggles shaded.
    comp.injectPointerMotionAbsolute(110, shadeCx, shadeCy);
    comp.injectPointerButton(111, BTN_LEFT, true);
    comp.injectPointerButton(112, BTN_LEFT, false);
    QVERIFY(comp.isViewShaded(v1));

    // Wheel down over titlebar via injectPointerScrollGroup (native DRM/libinput path) -> executes configured Shade
    // action (unshades).
    const double tbCenterX = vh1->geometry.x + vh1->geometry.width * 0.5;
    const double tbCenterY = titlebarTopY + tbH * 0.5;
    comp.injectPointerMotionAbsolute(120, tbCenterX, tbCenterY);
    comp.injectPointerScrollGroup(121, 0, /*hasVert=*/true, 10.0, false, 0, false, false, 0.0, false, 0, false);
    QVERIFY(!comp.isViewShaded(v1));

    // Map 2nd window -> v1 becomes unfocused and gains enabled ssdDimOverlayNode with alpha ~0.35; v2 focused has it
    // disabled!
    winCfg.floatingPlacement = FloatingPlacementPolicy::UnderCursor;
    comp.setWindowBehaviorConfig(winCfg);
    comp.injectPointerMotionAbsolute(130, 600.0, 420.0);
    TestToplevel w2;
    QVERIFY(w2.map(client, comp, 180, 120, 0xFF448822u, /*requestSsd=*/true));
    QCOMPARE(comp.views().size(), std::size_t{2});
    const ViewId v2 = (comp.views().ids()[0] == v1) ? comp.views().ids()[1] : comp.views().ids()[0];
    const ViewHot* vh2 = comp.views().hot(v2);
    QVERIFY(vh2 != nullptr);
    comp.focusView(v2);
    QCOMPARE(comp.activeView(), v2);
    QVERIFY(std::abs((vh2->geometry.x + vh2->geometry.width / 2) - 600) <= 4);

    // Advance focus fade so v1 settles to unfocused and v2 to focused.
    (void)comp.advanceEffects(comp.currentMonotonicNs() + 500'000'000ULL);
    const ViewHot* vh1After = comp.views().hot(v1);
    const ViewHot* vh2After = comp.views().hot(v2);
    QVERIFY(vh1After && vh1After->ssdDimOverlayNode.isValid());
    QVERIFY(vh2After && vh2After->ssdDimOverlayNode.isValid());
    const NodeHot* dim1 = comp.scene().hot(vh1After->ssdDimOverlayNode);
    const NodeHot* dim2 = comp.scene().hot(vh2After->ssdDimOverlayNode);
    QVERIFY(dim1 && hasNodeFlag(dim1->flags, NodeFlags::Enabled));
    QVERIFY(std::abs(dim1->colorRgba[3] - 0.35f) < 0.03f);
    QVERIFY(dim2 && !hasNodeFlag(dim2->flags, NodeFlags::Enabled));

    // Interactive move snap resistance: dragging v2 within 10px of left output edge snaps outer SSD border flush to x=0
    // (content x = borderWidth).
    QVERIFY(comp.setViewGeometry(v2, RectI{40, 100, 180, 120}, false));
    comp.injectPointerMotionAbsolute(200, 130.0, 100.0 - tbH * 0.5);
    comp.injectPointerButton(201, BTN_LEFT, true);
    comp.injectPointerMotionAbsolute(202, 98.0, 100.0 - tbH * 0.5); // raw x = 8 (< 16 snap)
    comp.injectPointerButton(203, BTN_LEFT, false);
    QCOMPARE(comp.views().hot(v2)->geometry.x, style.borderWidth);

    // Middle-click on v2 titlebar -> executes configured Minimize action.
    const ViewHot* vh2Now = comp.views().hot(v2);
    comp.injectPointerMotionAbsolute(210, vh2Now->geometry.x + 90.0, vh2Now->geometry.y - tbH * 0.5);
    comp.injectPointerButton(211, BTN_MIDDLE, true);
    comp.injectPointerButton(212, BTN_MIDDLE, false);
    QVERIFY(comp.views().hot(v2)->minimized);

    w2.destroy();
    w1.destroy();
    client.disconnect();
}

void Phase12EffectsTest::svgThemePackFrameBordersOrnamentsLayoutAndPackages()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    // Simulate a phosphor-packages installation directory: <root>/packages/aurora-pkg/decorations/aurora/
    const QString packagesRoot = dir.filePath(QStringLiteral("packages"));
    const QString packDir = packagesRoot + QStringLiteral("/aurora-pkg/decorations/aurora");
    QVERIFY(QDir().mkpath(packDir));

    auto writeFile = [](const QString& path, const QByteArray& data) -> bool {
        QFile f(path);
        if (!f.open(QIODevice::WriteOnly)) {
            return false;
        }
        return f.write(data) == data.size();
    };

    const QByteArray frameSvg =
        "<svg xmlns='http://www.w3.org/2000/svg' width='64' height='64'>"
        "<rect x='0' y='0' width='64' height='64' fill='{{accent}}'/>"
        "</svg>";
    const QByteArray cornerSvg =
        "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='16'>"
        "<circle cx='8' cy='8' r='8' fill='{{danger}}'/>"
        "</svg>";
    const QByteArray manifest = R"json({
        "id": "aurora",
        "name": "Aurora Frame",
        "surfaceShaderPack": "glass",
        "frameSvg": "frame.svg",
        "frameNineSlice": {"left": 8, "top": 8, "right": 8, "bottom": 8},
        "cornerOrnaments": {
            "topLeft": "corner.svg",
            "topRight": "corner.svg",
            "bottomLeft": "corner.svg",
            "bottomRight": "corner.svg",
            "size": 16
        },
        "titlebarPadding": {"left": 24, "top": 4, "right": 20, "bottom": 4},
        "buttonSize": 22,
        "buttonGap": 4,
        "buttonMargin": 10,
        "buttonRects": {
            "close": {"x": -30, "y": 6, "width": 20, "height": 20}
        },
        "paletteDefaults": {
            "accent": "#22d3ee",
            "danger": "#f43f5e"
        }
    })json";

    QVERIFY(writeFile(packDir + QStringLiteral("/frame.svg"), frameSvg));
    QVERIFY(writeFile(packDir + QStringLiteral("/corner.svg"), cornerSvg));
    QVERIFY(writeFile(packDir + QStringLiteral("/manifest.json"), manifest));

    // Discover nested decoration pack inside a phosphor-packages store root.
    const auto discovered = discoverDecorationThemePacks({packagesRoot});
    bool foundAurora = false;
    DecorationThemePack aurora;
    for (const DecorationThemePack& p : discovered) {
        if (p.id == QLatin1String("aurora")) {
            foundAurora = true;
            aurora = p;
            break;
        }
    }
    QVERIFY(foundAurora);
    QVERIFY(aurora.hasFrameChrome());
    QCOMPARE(aurora.surfaceShaderPack, QStringLiteral("glass"));
    QCOMPARE(aurora.frameNineSlice.left, 8);
    QCOMPARE(aurora.cornerOrnaments.sizePx, 16);
    QVERIFY(!aurora.cornerOrnaments.topLeft.isEmpty());
    QVERIFY(!aurora.cornerOrnaments.bottomRight.isEmpty());
    QCOMPARE(aurora.layoutMetrics.paddingLeft, 24);
    QCOMPARE(aurora.layoutMetrics.paddingRight, 20);
    QCOMPARE(aurora.layoutMetrics.buttonSize, 22);
    QVERIFY(aurora.layoutMetrics.hasCustomButtonRects);

    // Manifest layout metrics and negative right-anchored buttonRects apply in computeSsdButtonLayout().
    DecorationStyle style;
    style.themeFollowsPalette = false;
    style.themeLayout = aurora.layoutMetrics;
    std::int32_t titleL = 0;
    std::int32_t titleR = 0;
    const SsdButtonLayout layout = computeSsdButtonLayout(400, 42, style, titleL, titleR);
    QCOMPARE(titleL, 24);
    bool sawCustomClose = false;
    RectI closeRect;
    for (const SsdButtonSlot& slot : layout) {
        if (slot.button == SsdButton::Close) {
            sawCustomClose = true;
            closeRect = slot.localRect;
            QCOMPARE(slot.localRect.x, 370);
            QCOMPARE(slot.localRect.y, 6);
            QCOMPARE(slot.localRect.width, 20);
            QCOMPARE(slot.localRect.height, 20);
        }
    }
    QVERIFY(sawCustomClose);
    // Auto-placed right buttons must not intersect the custom-placed Close button.
    for (const SsdButtonSlot& slot : layout) {
        if (slot.button != SsdButton::Close) {
            QVERIFY(!slot.localRect.intersects(closeRect));
        }
    }

    // Frame overlay rasterizes 9-slice frame + corner ornaments and clears both titlebar and client interior.
    const QImage frameImg = SsdChromeCache::rasterizeFrameOverlay(/*outerW=*/220, /*outerH=*/180, /*bw=*/10, /*tbH=*/32,
                                                                  /*scale=*/1.0, /*focusFade=*/1.0f, style, aurora);
    QVERIFY(!frameImg.isNull());
    QCOMPARE(frameImg.width(), 220);
    QCOMPARE(frameImg.height(), 180);
    // Corner ornament pixel near (8, 8) is opaque red (#f43f5e).
    const QColor tlPx = frameImg.pixelColor(8, 8);
    QVERIFY(tlPx.alpha() > 200);
    QVERIFY(tlPx.red() > tlPx.blue());
    // Outer top border ring pixel (110, 4) is opaque.
    QVERIFY(frameImg.pixelColor(110, 4).alpha() > 200);
    // Titlebar interior (110, 20) and client body interior (110, 110) must both be completely transparent.
    QCOMPARE(frameImg.pixelColor(110, 20).alpha(), 0);
    QCOMPARE(frameImg.pixelColor(110, 110).alpha(), 0);
}

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("phosphor"));
    QGuiApplication app(argc, argv);
    Phase12EffectsTest test;
    return QTest::qExec(&test, argc, argv);
}

#include "test_phase12_effects.moc"
