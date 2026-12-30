// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <core/Compositor.h>
#include <gpu/GpuDevice.h>
#include <gpu/Renderer.h>

#include <QDir>
#include <QGuiApplication>
#include <QImage>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtPlugin>
#include <QtTest>

Q_IMPORT_PLUGIN(PhosphorIntegrationPlugin)

#include <wayland-client.h>
#include <wayland-server-core.h>

#include "ext-foreign-toplevel-list-v1-client-protocol.h"
#include "primary-selection-unstable-v1-client-protocol.h"
#include "security-context-v1-client-protocol.h"
#include "wlr-data-control-unstable-v1-client-protocol.h"
#include "wlr-foreign-toplevel-management-unstable-v1-client-protocol.h"
#include "wlr-gamma-control-unstable-v1-client-protocol.h"
#include "wlr-output-management-unstable-v1-client-protocol.h"
#include "wlr-output-power-management-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#include "xdg-toplevel-drag-v1-client-protocol.h"
#ifdef PHOSPHOR_HAVE_EXT_DATA_CONTROL
#include "ext-data-control-v1-client-protocol.h"
#endif
#ifdef PHOSPHOR_HAVE_EXT_WORKSPACE
#include "ext-workspace-v1-client-protocol.h"
#endif

#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

using namespace Phosphor;

namespace {

struct ScopedTestEnv
{
    QTemporaryDir dir;
    struct SavedVar
    {
        QByteArray name;
        QByteArray value;
        bool wasSet = false;
    };
    std::vector<SavedVar> saved;

    void setOrUnset(const char* name, const QByteArray* newValue)
    {
        SavedVar sv;
        sv.name = QByteArray(name);
        sv.wasSet = qEnvironmentVariableIsSet(name);
        if (sv.wasSet) {
            sv.value = qgetenv(name);
        }
        saved.push_back(std::move(sv));
        if (newValue) {
            qputenv(name, *newValue);
        } else {
            qunsetenv(name);
        }
    }

    ScopedTestEnv()
    {
        if (dir.isValid()) {
            const QByteArray root = dir.path().toUtf8();
            const QByteArray home = root + "/home";
            const QByteArray runtime = root + "/runtime";
            const QByteArray config = root + "/config";
            const QByteArray cache = root + "/cache";
            const QByteArray data = root + "/data";
            const QByteArray state = root + "/state";
            QDir().mkpath(QString::fromUtf8(home));
            QDir().mkpath(QString::fromUtf8(runtime));
            QDir().mkpath(QString::fromUtf8(config));
            QDir().mkpath(QString::fromUtf8(cache));
            QDir().mkpath(QString::fromUtf8(data));
            QDir().mkpath(QString::fromUtf8(state));
            setOrUnset("HOME", &home);
            setOrUnset("XDG_RUNTIME_DIR", &runtime);
            setOrUnset("XDG_CONFIG_HOME", &config);
            setOrUnset("XDG_CACHE_HOME", &cache);
            setOrUnset("XDG_DATA_HOME", &data);
            setOrUnset("XDG_STATE_HOME", &state);
        }
        setOrUnset("WAYLAND_DISPLAY", nullptr);
        setOrUnset("DBUS_SESSION_BUS_ADDRESS", nullptr);
        setOrUnset("DISPLAY", nullptr);
        setOrUnset("PHOSPHOR_SOCKET", nullptr);
        setOrUnset("PHOSPHOR_VULKAN_VALIDATION", nullptr);
    }

    ~ScopedTestEnv()
    {
        for (auto it = saved.rbegin(); it != saved.rend(); ++it) {
            if (it->wasSet) {
                qputenv(it->name.constData(), it->value);
            } else {
                qunsetenv(it->name.constData());
            }
        }
    }
};

struct ShmBuf
{
    wl_shm_pool* pool = nullptr;
    wl_buffer* buffer = nullptr;
    std::uint8_t* data = nullptr;
    std::size_t size = 0;

    ~ShmBuf()
    {
        if (buffer) {
            wl_buffer_destroy(buffer);
        }
        if (pool) {
            wl_shm_pool_destroy(pool);
        }
        if (data && data != MAP_FAILED) {
            ::munmap(data, size);
        }
    }

    bool create(wl_shm* shm, std::int32_t w, std::int32_t h, std::uint32_t argbPixel = 0xFFFFFFFFu)
    {
        const std::size_t stride = static_cast<std::size_t>(w) * 4;
        size = stride * static_cast<std::size_t>(h);
        const int fd = ::memfd_create("phosphor-test-7b", MFD_CLOEXEC);
        if (fd < 0) {
            return false;
        }
        if (::ftruncate(fd, static_cast<off_t>(size)) != 0) {
            ::close(fd);
            return false;
        }
        void* mem = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (mem == MAP_FAILED) {
            ::close(fd);
            return false;
        }
        data = static_cast<std::uint8_t*>(mem);
        auto* px = reinterpret_cast<std::uint32_t*>(data);
        for (std::size_t i = 0; i < static_cast<std::size_t>(w) * static_cast<std::size_t>(h); ++i) {
            px[i] = argbPixel;
        }
        pool = wl_shm_create_pool(shm, fd, static_cast<std::int32_t>(size));
        ::close(fd);
        if (!pool) {
            return false;
        }
        buffer = wl_shm_pool_create_buffer(pool, 0, w, h, static_cast<std::int32_t>(stride), WL_SHM_FORMAT_ARGB8888);
        return buffer != nullptr;
    }
};

// Each offer that the compositor creates in a test client, freed before the client disconnects.
// libwayland-client creates a proxy for each new offer, also for a device without a listener, and
// frees none of them at the disconnect. A test opens a jar after its clients. A block with a client
// of its own opens a nested jar after that client.
class ScopedOfferJar
{
public:
    ScopedOfferJar()
        : m_previous(s_current)
    {
        s_current = this;
    }
    ~ScopedOfferJar()
    {
        for (wl_proxy* const offer : m_offers) {
            wl_proxy_destroy(offer);
        }
        s_current = m_previous;
    }
    ScopedOfferJar(const ScopedOfferJar&) = delete;
    ScopedOfferJar& operator=(const ScopedOfferJar&) = delete;

    static void add(void* offer)
    {
        if (offer && s_current) {
            s_current->m_offers.insert(static_cast<wl_proxy*>(offer));
        }
    }
    /// Remove @p offer from the jar that holds it. True when a jar held it: the caller destroys it.
    [[nodiscard]] static bool take(void* offer)
    {
        for (ScopedOfferJar* jar = s_current; offer && jar; jar = jar->m_previous) {
            if (jar->m_offers.erase(static_cast<wl_proxy*>(offer)) > 0) {
                return true;
            }
        }
        return false;
    }

private:
    static inline ScopedOfferJar* s_current = nullptr;
    ScopedOfferJar* m_previous = nullptr;
    std::unordered_set<wl_proxy*> m_offers;
};

// A data device listener that only keeps the offers, for a device whose events a test does not read.
const wl_data_device_listener kKeepOffersDataDeviceListener = {
    .data_offer =
        [](void*, wl_data_device*, wl_data_offer* o) {
            ScopedOfferJar::add(o);
        },
    .enter = [](void*, wl_data_device*, std::uint32_t, wl_surface*, wl_fixed_t, wl_fixed_t, wl_data_offer*) { },
    .leave = [](void*, wl_data_device*) { },
    .motion = [](void*, wl_data_device*, std::uint32_t, wl_fixed_t, wl_fixed_t) { },
    .drop = [](void*, wl_data_device*) { },
    .selection = [](void*, wl_data_device*, wl_data_offer*) { },
};

struct ClientConn
{
    wl_display* dpy = nullptr;
    wl_registry* reg = nullptr;
    wl_compositor* compositor = nullptr;
    wl_shm* shm = nullptr;
    wl_seat* seat = nullptr;
    wl_pointer* pointer = nullptr;
    wl_data_device_manager* dataMgr = nullptr;
    zwp_primary_selection_device_manager_v1* primaryMgr = nullptr;
    zwlr_data_control_manager_v1* wlrDataCtrlMgr = nullptr;
#ifdef PHOSPHOR_HAVE_EXT_DATA_CONTROL
    ext_data_control_manager_v1* extDataCtrlMgr = nullptr;
#endif
    xdg_wm_base* wmBase = nullptr;
    xdg_toplevel_drag_manager_v1* toplevelDragMgr = nullptr;
    zwlr_output_power_manager_v1* wlrOutputPowerMgr = nullptr;
    zwlr_gamma_control_manager_v1* wlrGammaMgr = nullptr;
    wp_security_context_manager_v1* securityCtxMgr = nullptr;
    std::vector<wl_output*> outputs;
    std::uint32_t lastButtonSerial = 0;

    bool bindExtraGlobals = true;
    bool sawWlrDataCtrl = false;
    bool sawExtDataCtrl = false;
    bool sawExtForeign = false;
    bool sawWlrForeign = false;
    bool sawWlrOutputMgr = false;
    bool sawWlrOutputPower = false;
    bool sawWlrGamma = false;

    ~ClientConn()
    {
        for (wl_output* o : outputs) {
            wl_output_destroy(o);
        }
        if (securityCtxMgr) {
            wp_security_context_manager_v1_destroy(securityCtxMgr);
        }
        if (wlrGammaMgr) {
            zwlr_gamma_control_manager_v1_destroy(wlrGammaMgr);
        }
        if (wlrOutputPowerMgr) {
            zwlr_output_power_manager_v1_destroy(wlrOutputPowerMgr);
        }
        if (toplevelDragMgr) {
            xdg_toplevel_drag_manager_v1_destroy(toplevelDragMgr);
        }
        if (wmBase) {
            xdg_wm_base_destroy(wmBase);
        }
#ifdef PHOSPHOR_HAVE_EXT_DATA_CONTROL
        if (extDataCtrlMgr) {
            ext_data_control_manager_v1_destroy(extDataCtrlMgr);
        }
#endif
        if (wlrDataCtrlMgr) {
            zwlr_data_control_manager_v1_destroy(wlrDataCtrlMgr);
        }
        if (primaryMgr) {
            zwp_primary_selection_device_manager_v1_destroy(primaryMgr);
        }
        if (dataMgr) {
            wl_data_device_manager_destroy(dataMgr);
        }
        if (pointer) {
            wl_pointer_destroy(pointer);
        }
        if (seat) {
            wl_seat_destroy(seat);
        }
        if (shm) {
            wl_shm_destroy(shm);
        }
        if (compositor) {
            wl_compositor_destroy(compositor);
        }
        if (reg) {
            wl_registry_destroy(reg);
        }
        if (dpy) {
            wl_display_disconnect(dpy);
        }
    }

    static void onSeatCaps(void* data, wl_seat* s, std::uint32_t caps)
    {
        auto* self = static_cast<ClientConn*>(data);
        if ((caps & WL_SEAT_CAPABILITY_POINTER) != 0 && !self->pointer) {
            self->pointer = wl_seat_get_pointer(s);
            static const wl_pointer_listener kPtrL = {
                .enter = [](void*, wl_pointer*, std::uint32_t, wl_surface*, wl_fixed_t, wl_fixed_t) { },
                .leave = [](void*, wl_pointer*, std::uint32_t, wl_surface*) { },
                .motion = [](void*, wl_pointer*, std::uint32_t, wl_fixed_t, wl_fixed_t) { },
                .button =
                    [](void* d, wl_pointer*, std::uint32_t serial, std::uint32_t, std::uint32_t, std::uint32_t state) {
                        if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
                            static_cast<ClientConn*>(d)->lastButtonSerial = serial;
                        }
                    },
                .axis = [](void*, wl_pointer*, std::uint32_t, std::uint32_t, wl_fixed_t) { },
                .frame = [](void*, wl_pointer*) { },
                .axis_source = [](void*, wl_pointer*, std::uint32_t) { },
                .axis_stop = [](void*, wl_pointer*, std::uint32_t, std::uint32_t) { },
                .axis_discrete = [](void*, wl_pointer*, std::uint32_t, std::int32_t) { },
                .axis_value120 = [](void*, wl_pointer*, std::uint32_t, std::int32_t) { },
                .axis_relative_direction = [](void*, wl_pointer*, std::uint32_t, std::uint32_t) { },
#ifdef WL_POINTER_WARP_SINCE_VERSION
                .warp = nullptr,
#endif
            };
            wl_pointer_add_listener(self->pointer, &kPtrL, self);
        }
    }

    static void onGlobal(void* data, wl_registry* r, std::uint32_t name, const char* iface, std::uint32_t ver)
    {
        auto* self = static_cast<ClientConn*>(data);
        const std::string_view iv(iface);
        if (iv == wl_compositor_interface.name) {
            self->compositor = static_cast<wl_compositor*>(wl_registry_bind(r, name, &wl_compositor_interface, 4));
        } else if (iv == wl_shm_interface.name) {
            self->shm = static_cast<wl_shm*>(wl_registry_bind(r, name, &wl_shm_interface, 1));
        } else if (iv == wl_seat_interface.name) {
            self->seat = static_cast<wl_seat*>(wl_registry_bind(r, name, &wl_seat_interface, std::min(ver, 8u)));
            static const wl_seat_listener kSeatL = {
                .capabilities = &ClientConn::onSeatCaps,
                .name = [](void*, wl_seat*, const char*) { },
            };
            wl_seat_add_listener(self->seat, &kSeatL, self);
        } else if (iv == wl_output_interface.name) {
            self->outputs.push_back(
                static_cast<wl_output*>(wl_registry_bind(r, name, &wl_output_interface, std::min(ver, 4u))));
        } else if (iv == wl_data_device_manager_interface.name) {
            self->dataMgr = static_cast<wl_data_device_manager*>(
                wl_registry_bind(r, name, &wl_data_device_manager_interface, std::min(ver, 3u)));
        } else if (iv == zwp_primary_selection_device_manager_v1_interface.name) {
            self->primaryMgr = static_cast<zwp_primary_selection_device_manager_v1*>(
                wl_registry_bind(r, name, &zwp_primary_selection_device_manager_v1_interface, 1));
        } else if (iv == xdg_wm_base_interface.name) {
            self->wmBase =
                static_cast<xdg_wm_base*>(wl_registry_bind(r, name, &xdg_wm_base_interface, std::min(ver, 6u)));
            static const xdg_wm_base_listener kWmL = {
                .ping =
                    [](void*, xdg_wm_base* wb, std::uint32_t s) {
                        xdg_wm_base_pong(wb, s);
                    },
            };
            xdg_wm_base_add_listener(self->wmBase, &kWmL, nullptr);
        } else if (iv == xdg_toplevel_drag_manager_v1_interface.name) {
            self->toplevelDragMgr = static_cast<xdg_toplevel_drag_manager_v1*>(
                wl_registry_bind(r, name, &xdg_toplevel_drag_manager_v1_interface, 1));
        } else if (iv == wp_security_context_manager_v1_interface.name) {
            self->securityCtxMgr = static_cast<wp_security_context_manager_v1*>(
                wl_registry_bind(r, name, &wp_security_context_manager_v1_interface, 1));
        } else if (iv == zwlr_data_control_manager_v1_interface.name) {
            self->sawWlrDataCtrl = true;
            if (self->bindExtraGlobals) {
                self->wlrDataCtrlMgr = static_cast<zwlr_data_control_manager_v1*>(
                    wl_registry_bind(r, name, &zwlr_data_control_manager_v1_interface, std::min(ver, 2u)));
            }
        }
#ifdef PHOSPHOR_HAVE_EXT_DATA_CONTROL
        else if (iv == ext_data_control_manager_v1_interface.name) {
            self->sawExtDataCtrl = true;
            if (self->bindExtraGlobals) {
                self->extDataCtrlMgr = static_cast<ext_data_control_manager_v1*>(
                    wl_registry_bind(r, name, &ext_data_control_manager_v1_interface, 1));
            }
        }
#endif
        else if (iv == ext_foreign_toplevel_list_v1_interface.name) {
            self->sawExtForeign = true;
        } else if (iv == zwlr_foreign_toplevel_manager_v1_interface.name) {
            self->sawWlrForeign = true;
        } else if (iv == zwlr_output_manager_v1_interface.name) {
            self->sawWlrOutputMgr = true;
        } else if (iv == zwlr_output_power_manager_v1_interface.name) {
            self->sawWlrOutputPower = true;
            if (self->bindExtraGlobals) {
                self->wlrOutputPowerMgr = static_cast<zwlr_output_power_manager_v1*>(
                    wl_registry_bind(r, name, &zwlr_output_power_manager_v1_interface, 1));
            }
        } else if (iv == zwlr_gamma_control_manager_v1_interface.name) {
            self->sawWlrGamma = true;
            if (self->bindExtraGlobals) {
                self->wlrGammaMgr = static_cast<zwlr_gamma_control_manager_v1*>(
                    wl_registry_bind(r, name, &zwlr_gamma_control_manager_v1_interface, 1));
            }
        }
    }

    bool connect(std::string_view socketName)
    {
        dpy = wl_display_connect(std::string(socketName).c_str());
        if (!dpy) {
            return false;
        }
        reg = wl_display_get_registry(dpy);
        static const wl_registry_listener kRegL = {
            .global = &ClientConn::onGlobal,
            .global_remove = [](void*, wl_registry*, std::uint32_t) { },
        };
        wl_registry_add_listener(reg, &kRegL, this);
        return true;
    }

    bool connectFd(int fd)
    {
        dpy = wl_display_connect_to_fd(fd);
        if (!dpy) {
            return false;
        }
        reg = wl_display_get_registry(dpy);
        static const wl_registry_listener kRegL = {
            .global = &ClientConn::onGlobal,
            .global_remove = [](void*, wl_registry*, std::uint32_t) { },
        };
        wl_registry_add_listener(reg, &kRegL, this);
        return true;
    }
};

/// The outputs of HeadlessBackend with a hardware that can turn them off.
class PowerBackend final : public IBackend
{
public:
    PowerBackend(std::vector<OutputSpec> specs, std::function<void()> onPowerOff)
        : m_outputs(std::move(specs))
        , m_onPowerOff(std::move(onPowerOff))
    {
    }

    [[nodiscard]] std::string_view name() const noexcept override
    {
        return "power";
    }
    [[nodiscard]] bool start(Compositor& compositor) override
    {
        return m_outputs.start(compositor);
    }
    void stop(Compositor& compositor) override
    {
        m_outputs.stop(compositor);
    }
    [[nodiscard]] bool supportsHardwareOutputPower(OutputId) const noexcept override
    {
        return true;
    }
    bool setOutputPowerMode(OutputId, bool powerOn) override
    {
        if (!powerOn) {
            m_onPowerOff();
        }
        return !powerOn || !refusesOn;
    }

    bool refusesOn = false;

private:
    HeadlessBackend m_outputs;
    std::function<void()> m_onPowerOff;
};

void pump(Compositor& comp, std::initializer_list<ClientConn*> clients, int rounds = 8)
{
    for (int i = 0; i < rounds; ++i) {
        for (ClientConn* c : clients) {
            if (c && c->dpy && wl_display_get_error(c->dpy) == 0) {
                wl_display_flush(c->dpy);
            }
        }
        comp.display().dispatchPending(5);
        comp.applyCommits();
        comp.display().flushClients();
        for (ClientConn* c : clients) {
            if (c && c->dpy && wl_display_get_error(c->dpy) == 0) {
                wl_display_dispatch_pending(c->dpy);
                if (wl_display_prepare_read(c->dpy) == 0) {
                    pollfd pfd{wl_display_get_fd(c->dpy), POLLIN, 0};
                    if (::poll(&pfd, 1, 2) > 0) {
                        wl_display_read_events(c->dpy);
                    } else {
                        wl_display_cancel_read(c->dpy);
                    }
                    wl_display_dispatch_pending(c->dpy);
                }
            }
        }
    }
}

struct ToplevelClient
{
    wl_surface* surface = nullptr;
    xdg_surface* xdgSurf = nullptr;
    xdg_toplevel* toplevel = nullptr;
    std::uint32_t configuredSerial = 0;
    bool closeRequested = false;
    bool maximized = false;
    bool fullscreen = false;
    bool activated = false;

    ~ToplevelClient()
    {
        if (toplevel) {
            xdg_toplevel_destroy(toplevel);
        }
        if (xdgSurf) {
            xdg_surface_destroy(xdgSurf);
        }
        if (surface) {
            wl_surface_destroy(surface);
        }
    }

    void create(ClientConn& c)
    {
        surface = wl_compositor_create_surface(c.compositor);
        xdgSurf = xdg_wm_base_get_xdg_surface(c.wmBase, surface);
        toplevel = xdg_surface_get_toplevel(xdgSurf);
        static const xdg_surface_listener kXdgL = {
            .configure =
                [](void* d, xdg_surface*, std::uint32_t s) {
                    static_cast<ToplevelClient*>(d)->configuredSerial = s;
                },
        };
        static const xdg_toplevel_listener kTlL = {
            .configure =
                [](void* d, xdg_toplevel*, std::int32_t, std::int32_t, wl_array* states) {
                    auto* self = static_cast<ToplevelClient*>(d);
                    self->maximized = false;
                    self->fullscreen = false;
                    self->activated = false;
                    const auto* elems = static_cast<const std::uint32_t*>(states->data);
                    const std::size_t count = states->size / sizeof(std::uint32_t);
                    for (std::size_t i = 0; i < count; ++i) {
                        if (elems[i] == XDG_TOPLEVEL_STATE_MAXIMIZED) {
                            self->maximized = true;
                        } else if (elems[i] == XDG_TOPLEVEL_STATE_FULLSCREEN) {
                            self->fullscreen = true;
                        } else if (elems[i] == XDG_TOPLEVEL_STATE_ACTIVATED) {
                            self->activated = true;
                        }
                    }
                },
            .close =
                [](void* d, xdg_toplevel*) {
                    static_cast<ToplevelClient*>(d)->closeRequested = true;
                },
            .configure_bounds = [](void*, xdg_toplevel*, std::int32_t, std::int32_t) { },
            .wm_capabilities = [](void*, xdg_toplevel*, wl_array*) { },
        };
        xdg_surface_add_listener(xdgSurf, &kXdgL, this);
        xdg_toplevel_add_listener(toplevel, &kTlL, this);
    }
};

std::string readPipeString(int fd)
{
    std::string out;
    char buf[256];
    for (;;) {
        pollfd pfd{fd, POLLIN, 0};
        const int pr = ::poll(&pfd, 1, 2000);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (pr == 0) {
            break;
        }
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (n == 0) {
            break;
        }
        out.append(buf, static_cast<std::size_t>(n));
    }
    return out;
}

ViewId findViewByAppId(const Compositor& comp, std::string_view appId)
{
    for (const ViewId vid : comp.views().ids()) {
        if (const ViewCold* const vc = comp.views().cold(vid); vc && vc->appId == appId) {
            return vid;
        }
    }
    return {};
}

} // namespace

class TestPhase7bShell : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void testClipboardPrimaryAndDataControl()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        OutputSpec outSpec;
        outSpec.name = "HEADLESS-1";
        outSpec.width = 800;
        outSpec.height = 600;

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{outSpec})));
        auto cleanupComp = qScopeGuard([&]() {
            comp.shutdown();
        });

        ClientConn c1;
        ClientConn c2;
        ClientConn ctrl;
        const ScopedOfferJar offers;
        QVERIFY(c1.connect(comp.display().socketName()));
        QVERIFY(c2.connect(comp.display().socketName()));
        QVERIFY(ctrl.connect(comp.display().socketName()));
        pump(comp, {&c1, &c2, &ctrl});
        QVERIFY(c1.dataMgr && c2.dataMgr && c1.primaryMgr && c2.primaryMgr);
        QVERIFY(ctrl.wlrDataCtrlMgr != nullptr);
#ifdef PHOSPHOR_HAVE_EXT_DATA_CONTROL
        QVERIFY(ctrl.extDataCtrlMgr != nullptr);
#endif

        // Map one window per client so we can switch keyboard focus between c1 and c2.
        ToplevelClient w1;
        ToplevelClient w2;
        w1.create(c1);
        w2.create(c2);
        xdg_toplevel_set_app_id(w1.toplevel, "test.clip.c1");
        xdg_toplevel_set_app_id(w2.toplevel, "test.clip.c2");
        wl_surface_commit(w1.surface);
        wl_surface_commit(w2.surface);
        pump(comp, {&c1, &c2, &ctrl});

        ShmBuf b1;
        ShmBuf b2;
        QVERIFY(b1.create(c1.shm, 200, 200));
        QVERIFY(b2.create(c2.shm, 200, 200));
        xdg_surface_ack_configure(w1.xdgSurf, w1.configuredSerial);
        wl_surface_attach(w1.surface, b1.buffer, 0, 0);
        wl_surface_commit(w1.surface);
        xdg_surface_ack_configure(w2.xdgSurf, w2.configuredSerial);
        wl_surface_attach(w2.surface, b2.buffer, 0, 0);
        wl_surface_commit(w2.surface);
        pump(comp, {&c1, &c2, &ctrl});

        const ViewId v1 = findViewByAppId(comp, "test.clip.c1");
        const ViewId v2 = findViewByAppId(comp, "test.clip.c2");
        QVERIFY(v1.isValid() && v2.isValid());
        comp.focusView(v1);
        pump(comp, {&c1, &c2, &ctrl});

        // Create wl_data_device and primary selection device on c1 and c2.
        struct OfferTrack
        {
            wl_data_offer* clipOffer = nullptr;
            bool keepPreviousClipOffer = false;
            std::vector<std::string> clipMimes;
            zwp_primary_selection_offer_v1* primOffer = nullptr;
            std::vector<std::string> primMimes;
        } t2;

        wl_data_device* dev1 = wl_data_device_manager_get_data_device(c1.dataMgr, c1.seat);
        wl_data_device* dev2 = wl_data_device_manager_get_data_device(c2.dataMgr, c2.seat);
        zwp_primary_selection_device_v1* pdev1 =
            zwp_primary_selection_device_manager_v1_get_device(c1.primaryMgr, c1.seat);
        zwp_primary_selection_device_v1* pdev2 =
            zwp_primary_selection_device_manager_v1_get_device(c2.primaryMgr, c2.seat);
        zwlr_data_control_device_v1* wlrDev =
            zwlr_data_control_manager_v1_get_data_device(ctrl.wlrDataCtrlMgr, ctrl.seat);

        wl_data_source* clipSrc = wl_data_device_manager_create_data_source(c1.dataMgr);
        zwp_primary_selection_source_v1* primSrc = zwp_primary_selection_device_manager_v1_create_source(c1.primaryMgr);
        zwlr_data_control_source_v1* ctrlSrc = nullptr;
        zwlr_data_control_offer_v1* ctrlClipOffer = nullptr;
        zwlr_data_control_offer_v1* ctrlPrimOffer = nullptr;

        auto cleanupData = qScopeGuard([&]() {
            if (ScopedOfferJar::take(ctrlClipOffer)) {
                zwlr_data_control_offer_v1_destroy(ctrlClipOffer);
            }
            if (ScopedOfferJar::take(ctrlPrimOffer)) {
                zwlr_data_control_offer_v1_destroy(ctrlPrimOffer);
            }
            if (ctrlSrc) {
                zwlr_data_control_source_v1_destroy(ctrlSrc);
            }
            if (ScopedOfferJar::take(t2.clipOffer)) {
                wl_data_offer_destroy(t2.clipOffer);
            }
            if (ScopedOfferJar::take(t2.primOffer)) {
                zwp_primary_selection_offer_v1_destroy(t2.primOffer);
            }
            wl_data_source_destroy(clipSrc);
            zwp_primary_selection_source_v1_destroy(primSrc);
            zwlr_data_control_device_v1_destroy(wlrDev);
            zwp_primary_selection_device_v1_destroy(pdev2);
            zwp_primary_selection_device_v1_destroy(pdev1);
            wl_data_device_destroy(dev2);
            wl_data_device_destroy(dev1);
        });

        static const wl_data_offer_listener kOfferL = {
            .offer =
                [](void* d, wl_data_offer*, const char* m) {
                    static_cast<OfferTrack*>(d)->clipMimes.emplace_back(m);
                },
            .source_actions = [](void*, wl_data_offer*, std::uint32_t) { },
            .action = [](void*, wl_data_offer*, std::uint32_t) { },
        };
        static const wl_data_device_listener kDevL = {
            .data_offer =
                [](void* d, wl_data_device*, wl_data_offer* o) {
                    ScopedOfferJar::add(o);
                    wl_data_offer_add_listener(o, &kOfferL, d);
                },
            .enter = [](void*, wl_data_device*, std::uint32_t, wl_surface*, wl_fixed_t, wl_fixed_t, wl_data_offer*) { },
            .leave = [](void*, wl_data_device*) { },
            .motion = [](void*, wl_data_device*, std::uint32_t, wl_fixed_t, wl_fixed_t) { },
            .drop = [](void*, wl_data_device*) { },
            .selection =
                [](void* d, wl_data_device*, wl_data_offer* o) {
                    auto* tr = static_cast<OfferTrack*>(d);
                    if (tr->clipOffer && tr->clipOffer != o && !tr->keepPreviousClipOffer
                        && ScopedOfferJar::take(tr->clipOffer)) {
                        wl_data_offer_destroy(tr->clipOffer);
                    }
                    tr->clipOffer = o;
                },
        };
        wl_data_device_add_listener(dev2, &kDevL, &t2);
        wl_data_device_add_listener(dev1, &kKeepOffersDataDeviceListener, nullptr);

        static const zwp_primary_selection_offer_v1_listener kPOfferL = {
            .offer =
                [](void* d, zwp_primary_selection_offer_v1*, const char* m) {
                    static_cast<OfferTrack*>(d)->primMimes.emplace_back(m);
                },
        };
        static const zwp_primary_selection_device_v1_listener kPDevL = {
            .data_offer =
                [](void* d, zwp_primary_selection_device_v1*, zwp_primary_selection_offer_v1* o) {
                    ScopedOfferJar::add(o);
                    zwp_primary_selection_offer_v1_add_listener(o, &kPOfferL, d);
                },
            .selection =
                [](void* d, zwp_primary_selection_device_v1*, zwp_primary_selection_offer_v1* o) {
                    auto* tr = static_cast<OfferTrack*>(d);
                    if (tr->primOffer && tr->primOffer != o && ScopedOfferJar::take(tr->primOffer)) {
                        zwp_primary_selection_offer_v1_destroy(tr->primOffer);
                    }
                    tr->primOffer = o;
                },
        };
        zwp_primary_selection_device_v1_add_listener(pdev2, &kPDevL, &t2);
        static const zwp_primary_selection_device_v1_listener kKeepPOffersL = {
            .data_offer =
                [](void*, zwp_primary_selection_device_v1*, zwp_primary_selection_offer_v1* o) {
                    ScopedOfferJar::add(o);
                },
            .selection = [](void*, zwp_primary_selection_device_v1*, zwp_primary_selection_offer_v1*) { },
        };
        zwp_primary_selection_device_v1_add_listener(pdev1, &kKeepPOffersL, nullptr);

        struct CtrlTrack
        {
            zwlr_data_control_offer_v1** clipOffer = nullptr;
            zwlr_data_control_offer_v1** primOffer = nullptr;
        } ctrlTr{&ctrlClipOffer, &ctrlPrimOffer};
        static const zwlr_data_control_device_v1_listener kCtrlDevL = {
            .data_offer =
                [](void*, zwlr_data_control_device_v1*, zwlr_data_control_offer_v1* o) {
                    ScopedOfferJar::add(o);
                },
            .selection =
                [](void* d, zwlr_data_control_device_v1*, zwlr_data_control_offer_v1* o) {
                    auto* tr = static_cast<CtrlTrack*>(d);
                    if (*tr->clipOffer && *tr->clipOffer != o && ScopedOfferJar::take(*tr->clipOffer)) {
                        zwlr_data_control_offer_v1_destroy(*tr->clipOffer);
                    }
                    *tr->clipOffer = o;
                },
            .finished = [](void*, zwlr_data_control_device_v1*) { },
            .primary_selection =
                [](void* d, zwlr_data_control_device_v1*, zwlr_data_control_offer_v1* o) {
                    auto* tr = static_cast<CtrlTrack*>(d);
                    if (*tr->primOffer && *tr->primOffer != o && ScopedOfferJar::take(*tr->primOffer)) {
                        zwlr_data_control_offer_v1_destroy(*tr->primOffer);
                    }
                    *tr->primOffer = o;
                },
        };
        zwlr_data_control_device_v1_add_listener(wlrDev, &kCtrlDevL, &ctrlTr);

        bool clipSrcCancelled = false;
        static const wl_data_source_listener kSrcL = {
            .target = [](void*, wl_data_source*, const char*) { },
            .send =
                [](void*, wl_data_source*, const char*, std::int32_t fd) {
                    const char msg[] = "hello-clipboard";
                    (void)::write(fd, msg, sizeof(msg) - 1);
                    ::close(fd);
                },
            .cancelled =
                [](void* d, wl_data_source*) {
                    *static_cast<bool*>(d) = true;
                },
            .dnd_drop_performed = [](void*, wl_data_source*) { },
            .dnd_finished = [](void*, wl_data_source*) { },
            .action = [](void*, wl_data_source*, std::uint32_t) { },
        };
        wl_data_source_add_listener(clipSrc, &kSrcL, &clipSrcCancelled);
        wl_data_source_offer(clipSrc, "text/plain");

        static const zwp_primary_selection_source_v1_listener kPSrcL = {
            .send =
                [](void*, zwp_primary_selection_source_v1*, const char*, std::int32_t fd) {
                    const char msg[] = "hello-primary";
                    (void)::write(fd, msg, sizeof(msg) - 1);
                    ::close(fd);
                },
            .cancelled = [](void*, zwp_primary_selection_source_v1*) { },
        };
        zwp_primary_selection_source_v1_add_listener(primSrc, &kPSrcL, nullptr);
        zwp_primary_selection_source_v1_offer(primSrc, "text/plain");

        wl_data_device_set_selection(dev1, clipSrc, 1);
        zwp_primary_selection_device_v1_set_selection(pdev1, primSrc, 2);
        pump(comp, {&c1, &c2, &ctrl});

        // Privileged data-control immediately received both offers.
        QVERIFY(ctrlClipOffer != nullptr);
        QVERIFY(ctrlPrimOffer != nullptr);

        // Move keyboard focus to c2 -> c2 receives both clipboard and primary selection.
        comp.focusView(v2);
        pump(comp, {&c1, &c2, &ctrl});
        QVERIFY(t2.clipOffer != nullptr);
        QVERIFY(t2.primOffer != nullptr);

        int pipeClip[2] = {-1, -1};
        QCOMPARE(::pipe2(pipeClip, O_CLOEXEC), 0);
        auto closePipeClip = qScopeGuard([&]() {
            if (pipeClip[0] >= 0) {
                ::close(pipeClip[0]);
            }
            if (pipeClip[1] >= 0) {
                ::close(pipeClip[1]);
            }
        });
        wl_data_offer_receive(t2.clipOffer, "text/plain", pipeClip[1]);
        ::close(pipeClip[1]);
        pipeClip[1] = -1;
        pump(comp, {&c1, &c2, &ctrl});
        QCOMPARE(readPipeString(pipeClip[0]), std::string("hello-clipboard"));

        int pipePrim[2] = {-1, -1};
        QCOMPARE(::pipe2(pipePrim, O_CLOEXEC), 0);
        auto closePipePrim = qScopeGuard([&]() {
            if (pipePrim[0] >= 0) {
                ::close(pipePrim[0]);
            }
            if (pipePrim[1] >= 0) {
                ::close(pipePrim[1]);
            }
        });
        zwp_primary_selection_offer_v1_receive(t2.primOffer, "text/plain", pipePrim[1]);
        ::close(pipePrim[1]);
        pipePrim[1] = -1;
        pump(comp, {&c1, &c2, &ctrl});
        QCOMPARE(readPipeString(pipePrim[0]), std::string("hello-primary"));

        // Replace clipboard via privileged zwlr_data_control -> cancels c1 source and updates c2.
        ctrlSrc = zwlr_data_control_manager_v1_create_data_source(ctrl.wlrDataCtrlMgr);
        static const zwlr_data_control_source_v1_listener kCtrlSrcL = {
            .send =
                [](void*, zwlr_data_control_source_v1*, const char*, std::int32_t fd) {
                    const char msg[] = "from-data-control";
                    (void)::write(fd, msg, sizeof(msg) - 1);
                    ::close(fd);
                },
            .cancelled = [](void*, zwlr_data_control_source_v1*) { },
        };
        zwlr_data_control_source_v1_add_listener(ctrlSrc, &kCtrlSrcL, nullptr);
        zwlr_data_control_source_v1_offer(ctrlSrc, "text/plain");
        zwlr_data_control_device_v1_set_selection(wlrDev, ctrlSrc);
        pump(comp, {&c1, &c2, &ctrl});
        QVERIFY(clipSrcCancelled);
        QVERIFY(t2.clipOffer != nullptr);

        int pipeCtrl[2] = {-1, -1};
        QCOMPARE(::pipe2(pipeCtrl, O_CLOEXEC), 0);
        auto closePipeCtrl = qScopeGuard([&]() {
            if (pipeCtrl[0] >= 0) {
                ::close(pipeCtrl[0]);
            }
            if (pipeCtrl[1] >= 0) {
                ::close(pipeCtrl[1]);
            }
        });
        wl_data_offer_receive(t2.clipOffer, "text/plain", pipeCtrl[1]);
        ::close(pipeCtrl[1]);
        pipeCtrl[1] = -1;
        pump(comp, {&c1, &c2, &ctrl});
        QCOMPARE(readPipeString(pipeCtrl[0]), std::string("from-data-control"));

        // Stale offer receive after focus loss must not leak clipboard contents.
        wl_data_offer* staleOffer = t2.clipOffer;
        t2.keepPreviousClipOffer = true;
        auto destroyStaleOffer = qScopeGuard([&]() {
            t2.keepPreviousClipOffer = false;
            if (staleOffer && staleOffer != t2.clipOffer && ScopedOfferJar::take(staleOffer)) {
                wl_data_offer_destroy(staleOffer);
            }
        });
        comp.focusView(v1);
        pump(comp, {&c1, &c2, &ctrl});
        QVERIFY(t2.clipOffer == nullptr);
        {
            int stalePipe[2] = {-1, -1};
            QCOMPARE(::pipe2(stalePipe, O_CLOEXEC), 0);
            auto closeStale = qScopeGuard([&]() {
                if (stalePipe[0] >= 0) {
                    ::close(stalePipe[0]);
                }
                if (stalePipe[1] >= 0) {
                    ::close(stalePipe[1]);
                }
            });
            wl_data_offer_receive(staleOffer, "text/plain", stalePipe[1]);
            ::close(stalePipe[1]);
            stalePipe[1] = -1;
            pump(comp, {&c1, &c2, &ctrl});
            QCOMPARE(readPipeString(stalePipe[0]), std::string{});
        }
        destroyStaleOffer.dismiss();
        t2.keepPreviousClipOffer = false;
        if (staleOffer && staleOffer != t2.clipOffer && ScopedOfferJar::take(staleOffer)) {
            wl_data_offer_destroy(staleOffer);
        }
        staleOffer = nullptr;
        comp.focusView(v2);
        pump(comp, {&c1, &c2, &ctrl});

#ifdef PHOSPHOR_HAVE_EXT_DATA_CONTROL
        // Behavioral test for ext-data-control-v1 (receive offer, set selection, and INVALID_OFFER).
        {
            ext_data_control_offer_v1* extClipOffer = nullptr;
            ext_data_control_device_v1* extDev =
                ext_data_control_manager_v1_get_data_device(ctrl.extDataCtrlMgr, ctrl.seat);
            ext_data_control_source_v1* extSrc = ext_data_control_manager_v1_create_data_source(ctrl.extDataCtrlMgr);
            auto cleanupExt = qScopeGuard([&]() {
                if (ScopedOfferJar::take(extClipOffer)) {
                    ext_data_control_offer_v1_destroy(extClipOffer);
                }
                ext_data_control_source_v1_destroy(extSrc);
                ext_data_control_device_v1_destroy(extDev);
            });
            static const ext_data_control_device_v1_listener kExtDevL = {
                .data_offer =
                    [](void*, ext_data_control_device_v1*, ext_data_control_offer_v1* o) {
                        ScopedOfferJar::add(o);
                    },
                .selection =
                    [](void* d, ext_data_control_device_v1*, ext_data_control_offer_v1* o) {
                        auto** slot = static_cast<ext_data_control_offer_v1**>(d);
                        if (*slot && *slot != o && ScopedOfferJar::take(*slot)) {
                            ext_data_control_offer_v1_destroy(*slot);
                        }
                        *slot = o;
                    },
                .finished = [](void*, ext_data_control_device_v1*){},
                .primary_selection =
                    [](void*, ext_data_control_device_v1*, ext_data_control_offer_v1* o) {
                        if (ScopedOfferJar::take(o)) {
                            ext_data_control_offer_v1_destroy(o);
                        }
                    },
            };
            ext_data_control_device_v1_add_listener(extDev, &kExtDevL, &extClipOffer);
            pump(comp, {&c1, &c2, &ctrl});
            QVERIFY(extClipOffer != nullptr);

            static const ext_data_control_source_v1_listener kExtSrcL = {
                .send =
                    [](void*, ext_data_control_source_v1*, const char*, std::int32_t fd) {
                        const char msg[] = "from-ext-data-control";
                        (void)::write(fd, msg, sizeof(msg) - 1);
                        ::close(fd);
                    },
                .cancelled = [](void*, ext_data_control_source_v1*){},
            };
            ext_data_control_source_v1_add_listener(extSrc, &kExtSrcL, nullptr);
            ext_data_control_source_v1_offer(extSrc, "text/plain");
            ext_data_control_device_v1_set_selection(extDev, extSrc);
            pump(comp, {&c1, &c2, &ctrl});
            QVERIFY(t2.clipOffer != nullptr);

            int pipeExt[2] = {-1, -1};
            QCOMPARE(::pipe2(pipeExt, O_CLOEXEC), 0);
            auto closePipeExt = qScopeGuard([&]() {
                if (pipeExt[0] >= 0) {
                    ::close(pipeExt[0]);
                }
                if (pipeExt[1] >= 0) {
                    ::close(pipeExt[1]);
                }
            });
            wl_data_offer_receive(t2.clipOffer, "text/plain", pipeExt[1]);
            ::close(pipeExt[1]);
            pipeExt[1] = -1;
            pump(comp, {&c1, &c2, &ctrl});
            QCOMPARE(readPipeString(pipeExt[0]), std::string("from-ext-data-control"));

            ClientConn badExt;
            const ScopedOfferJar badExtOffers;
            QVERIFY(badExt.connect(comp.display().socketName()));
            pump(comp, {&badExt});
            QVERIFY(badExt.extDataCtrlMgr != nullptr);
            ext_data_control_device_v1* bDev =
                ext_data_control_manager_v1_get_data_device(badExt.extDataCtrlMgr, badExt.seat);
            static const ext_data_control_device_v1_listener kKeepExtOffersL = {
                .data_offer =
                    [](void*, ext_data_control_device_v1*, ext_data_control_offer_v1* o) {
                        ScopedOfferJar::add(o);
                    },
                .selection = [](void*, ext_data_control_device_v1*, ext_data_control_offer_v1*){},
                .finished = [](void*, ext_data_control_device_v1*){},
                .primary_selection = [](void*, ext_data_control_device_v1*, ext_data_control_offer_v1*){},
            };
            ext_data_control_device_v1_add_listener(bDev, &kKeepExtOffersL, nullptr);
            ext_data_control_source_v1* bSrc = ext_data_control_manager_v1_create_data_source(badExt.extDataCtrlMgr);
            auto cleanupBadExt = qScopeGuard([&]() {
                ext_data_control_source_v1_destroy(bSrc);
                ext_data_control_device_v1_destroy(bDev);
            });
            // Each offer reaches the client before the protocol error: a client with an error
            // dispatches no more events, so the jar would not get an offer that came with it.
            pump(comp, {&badExt});
            ext_data_control_source_v1_offer(bSrc, "text/plain");
            ext_data_control_device_v1_set_selection(bDev, bSrc);
            pump(comp, {&badExt});
            QCOMPARE(wl_display_get_error(badExt.dpy), 0);
            ext_data_control_source_v1_offer(bSrc, "text/html");
            pump(comp, {&badExt});
            QCOMPARE(wl_display_get_error(badExt.dpy), EPROTO);
            const wl_interface* errIface = nullptr;
            std::uint32_t errId = 0;
            const std::uint32_t errCode = wl_display_get_protocol_error(badExt.dpy, &errIface, &errId);
            QVERIFY(errIface != nullptr);
            QCOMPARE(std::string(errIface->name), std::string("ext_data_control_source_v1"));
            QCOMPARE(errCode, static_cast<std::uint32_t>(EXT_DATA_CONTROL_SOURCE_V1_ERROR_INVALID_OFFER));
        }
#endif

        // Protocol error: offering on an already-used data-control source raises INVALID_OFFER.
        {
            ClientConn bad;
            const ScopedOfferJar badOffers;
            QVERIFY(bad.connect(comp.display().socketName()));
            pump(comp, {&bad});
            QVERIFY(bad.wlrDataCtrlMgr != nullptr);
            zwlr_data_control_device_v1* bDev =
                zwlr_data_control_manager_v1_get_data_device(bad.wlrDataCtrlMgr, bad.seat);
            static const zwlr_data_control_device_v1_listener kKeepWlrOffersL = {
                .data_offer =
                    [](void*, zwlr_data_control_device_v1*, zwlr_data_control_offer_v1* o) {
                        ScopedOfferJar::add(o);
                    },
                .selection = [](void*, zwlr_data_control_device_v1*, zwlr_data_control_offer_v1*) { },
                .finished = [](void*, zwlr_data_control_device_v1*) { },
                .primary_selection = [](void*, zwlr_data_control_device_v1*, zwlr_data_control_offer_v1*) { },
            };
            zwlr_data_control_device_v1_add_listener(bDev, &kKeepWlrOffersL, nullptr);
            zwlr_data_control_source_v1* bSrc = zwlr_data_control_manager_v1_create_data_source(bad.wlrDataCtrlMgr);
            auto cleanupBad = qScopeGuard([&]() {
                zwlr_data_control_source_v1_destroy(bSrc);
                zwlr_data_control_device_v1_destroy(bDev);
            });
            // Each offer reaches the client before the protocol error.
            pump(comp, {&bad});
            zwlr_data_control_source_v1_offer(bSrc, "text/plain");
            zwlr_data_control_device_v1_set_selection(bDev, bSrc);
            pump(comp, {&bad});
            QCOMPARE(wl_display_get_error(bad.dpy), 0);
            zwlr_data_control_source_v1_offer(bSrc, "text/html");
            pump(comp, {&bad});
            QCOMPARE(wl_display_get_error(bad.dpy), EPROTO);
            const wl_interface* errIface = nullptr;
            std::uint32_t errId = 0;
            const std::uint32_t errCode = wl_display_get_protocol_error(bad.dpy, &errIface, &errId);
            QVERIFY(errIface != nullptr);
            QCOMPARE(std::string(errIface->name), std::string("zwlr_data_control_source_v1"));
            QCOMPARE(errCode, static_cast<std::uint32_t>(ZWLR_DATA_CONTROL_SOURCE_V1_ERROR_INVALID_OFFER));
        }
    }

    void testDragAndDropAndToplevelDrag()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        OutputSpec outSpec;
        outSpec.name = "HEADLESS-1";
        outSpec.width = 1000;
        outSpec.height = 600;

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{outSpec})));
        auto cleanupComp = qScopeGuard([&]() {
            comp.shutdown();
        });

        ClientConn c1;
        ClientConn c2;
        const ScopedOfferJar offers;
        QVERIFY(c1.connect(comp.display().socketName()));
        QVERIFY(c2.connect(comp.display().socketName()));
        pump(comp, {&c1, &c2});
        QVERIFY(c1.dataMgr && c2.dataMgr && c1.toplevelDragMgr);

        ToplevelClient w1;
        ToplevelClient draggedWin;
        ToplevelClient w2;
        w1.create(c1);
        draggedWin.create(c1);
        w2.create(c2);
        xdg_toplevel_set_app_id(w1.toplevel, "test.dnd.src");
        xdg_toplevel_set_app_id(draggedWin.toplevel, "test.dnd.dragged");
        xdg_toplevel_set_app_id(w2.toplevel, "test.dnd.dst");
        wl_surface_commit(w1.surface);
        wl_surface_commit(draggedWin.surface);
        wl_surface_commit(w2.surface);
        pump(comp, {&c1, &c2});

        ShmBuf b1;
        ShmBuf bDrag;
        ShmBuf b2;
        ShmBuf bIcon;
        QVERIFY(b1.create(c1.shm, 300, 300));
        QVERIFY(bDrag.create(c1.shm, 120, 80));
        QVERIFY(b2.create(c2.shm, 300, 300));
        QVERIFY(bIcon.create(c1.shm, 32, 32));
        xdg_surface_ack_configure(w1.xdgSurf, w1.configuredSerial);
        wl_surface_attach(w1.surface, b1.buffer, 0, 0);
        wl_surface_commit(w1.surface);
        xdg_surface_ack_configure(draggedWin.xdgSurf, draggedWin.configuredSerial);
        wl_surface_attach(draggedWin.surface, bDrag.buffer, 0, 0);
        wl_surface_commit(draggedWin.surface);
        xdg_surface_ack_configure(w2.xdgSurf, w2.configuredSerial);
        wl_surface_attach(w2.surface, b2.buffer, 0, 0);
        wl_surface_commit(w2.surface);
        pump(comp, {&c1, &c2});

        const ViewId v1 = findViewByAppId(comp, "test.dnd.src");
        const ViewId vDrag = findViewByAppId(comp, "test.dnd.dragged");
        const ViewId v2 = findViewByAppId(comp, "test.dnd.dst");
        QVERIFY(v1.isValid() && vDrag.isValid() && v2.isValid());
        comp.setViewGeometry(v1, RectI{0, 0, 300, 300});
        comp.setViewGeometry(vDrag, RectI{40, 40, 120, 80});
        comp.setViewGeometry(v2, RectI{500, 0, 300, 300});
        comp.raiseView(v1);
        comp.raiseView(v2);
        comp.tickFrame(1);

        struct DropTargetState
        {
            wl_data_offer* dndOffer = nullptr;
            bool entered = false;
            bool dropped = false;
            std::uint32_t action = 0;
        } dst;

        wl_data_device* dev1 = wl_data_device_manager_get_data_device(c1.dataMgr, c1.seat);
        wl_data_device* dev2 = wl_data_device_manager_get_data_device(c2.dataMgr, c2.seat);
        wl_data_source* src = wl_data_device_manager_create_data_source(c1.dataMgr);
        xdg_toplevel_drag_v1* tlDrag = xdg_toplevel_drag_manager_v1_get_xdg_toplevel_drag(c1.toplevelDragMgr, src);

        auto cleanupDnd = qScopeGuard([&]() {
            if (ScopedOfferJar::take(dst.dndOffer)) {
                wl_data_offer_destroy(dst.dndOffer);
            }
            xdg_toplevel_drag_v1_destroy(tlDrag);
            wl_data_source_destroy(src);
            wl_data_device_destroy(dev2);
            wl_data_device_destroy(dev1);
        });

        bool dropPerformed = false;
        bool dndFinished = false;
        struct SrcFlags
        {
            bool* dropPerf;
            bool* finished;
        } sf{&dropPerformed, &dndFinished};
        static const wl_data_source_listener kSrcL = {
            .target = [](void*, wl_data_source*, const char*) { },
            .send =
                [](void*, wl_data_source*, const char*, std::int32_t fd) {
                    const char msg[] = "drag-payload";
                    (void)::write(fd, msg, sizeof(msg) - 1);
                    ::close(fd);
                },
            .cancelled = [](void*, wl_data_source*) { },
            .dnd_drop_performed =
                [](void* d, wl_data_source*) {
                    *static_cast<SrcFlags*>(d)->dropPerf = true;
                },
            .dnd_finished =
                [](void* d, wl_data_source*) {
                    *static_cast<SrcFlags*>(d)->finished = true;
                },
            .action = [](void*, wl_data_source*, std::uint32_t) { },
        };
        wl_data_source_add_listener(src, &kSrcL, &sf);
        wl_data_source_offer(src, "text/plain");
        wl_data_source_set_actions(src,
                                   WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY | WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE);
        xdg_toplevel_drag_v1_attach(tlDrag, draggedWin.toplevel, 10, 15);

        static const wl_data_offer_listener kDndOfferL = {
            .offer = [](void*, wl_data_offer*, const char*) { },
            .source_actions = [](void*, wl_data_offer*, std::uint32_t) { },
            .action =
                [](void* d, wl_data_offer*, std::uint32_t a) {
                    static_cast<DropTargetState*>(d)->action = a;
                },
        };
        static const wl_data_device_listener kDstDevL = {
            .data_offer =
                [](void* d, wl_data_device*, wl_data_offer* o) {
                    ScopedOfferJar::add(o);
                    wl_data_offer_add_listener(o, &kDndOfferL, d);
                },
            .enter =
                [](void* d, wl_data_device*, std::uint32_t serial, wl_surface*, wl_fixed_t, wl_fixed_t,
                   wl_data_offer* o) {
                    auto* s = static_cast<DropTargetState*>(d);
                    s->entered = true;
                    s->dndOffer = o;
                    if (o) {
                        wl_data_offer_accept(o, serial, "text/plain");
                        wl_data_offer_set_actions(o, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY,
                                                  WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
                    }
                },
            .leave = [](void*, wl_data_device*) { },
            .motion = [](void*, wl_data_device*, std::uint32_t, wl_fixed_t, wl_fixed_t) { },
            .drop =
                [](void* d, wl_data_device*) {
                    static_cast<DropTargetState*>(d)->dropped = true;
                },
            .selection = [](void*, wl_data_device*, wl_data_offer*) { },
        };
        wl_data_device_add_listener(dev2, &kDstDevL, &dst);
        wl_data_device_add_listener(dev1, &kKeepOffersDataDeviceListener, nullptr);

        // Press mouse button over v1 to obtain a valid button press serial.
        comp.injectPointerMotionAbsolute(10, 100.0, 100.0);
        comp.injectPointerButton(11, BTN_LEFT, true);
        pump(comp, {&c1, &c2});
        QVERIFY(c1.lastButtonSerial != 0);

        // Create a mapped drag icon surface to verify drag icons and dragged toplevels
        // do not intercept drop target hit-testing.
        wl_surface* iconSurf = wl_compositor_create_surface(c1.compositor);
        auto cleanupIcon = qScopeGuard([&]() {
            wl_surface_destroy(iconSurf);
        });

        // Start drag with mapped icon and move pointer over v2 (600, 100).
        wl_data_device_start_drag(dev1, src, w1.surface, iconSurf, c1.lastButtonSerial);
        wl_surface_attach(iconSurf, bIcon.buffer, 0, 0);
        wl_surface_commit(iconSurf);
        pump(comp, {&c1, &c2});
        QVERIFY(comp.dataDevice().isDragActive());

        comp.injectPointerMotionAbsolute(12, 600.0, 100.0);
        pump(comp, {&c1, &c2});
        QVERIFY(dst.entered);
        QVERIFY(dst.dndOffer != nullptr);
        QCOMPARE(dst.action, static_cast<std::uint32_t>(WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY));

        // Verify xdg_toplevel_drag moved draggedWin to (600 - 10, 100 - 15) = (590, 85).
        const ViewHot* const dragVh = comp.views().hot(vDrag);
        QVERIFY(dragVh != nullptr);
        QCOMPARE(dragVh->geometry.x, 590);
        QCOMPARE(dragVh->geometry.y, 85);

        // Release mouse button -> drop performed, receive payload, and finish drag.
        comp.injectPointerButton(13, BTN_LEFT, false);
        pump(comp, {&c1, &c2});
        QVERIFY(dst.dropped);
        QVERIFY(dropPerformed);

        int pipeFd[2] = {-1, -1};
        QCOMPARE(::pipe2(pipeFd, O_CLOEXEC), 0);
        auto closePipe = qScopeGuard([&]() {
            if (pipeFd[0] >= 0) {
                ::close(pipeFd[0]);
            }
            if (pipeFd[1] >= 0) {
                ::close(pipeFd[1]);
            }
        });
        wl_data_offer_receive(dst.dndOffer, "text/plain", pipeFd[1]);
        ::close(pipeFd[1]);
        pipeFd[1] = -1;
        wl_data_offer_finish(dst.dndOffer);
        pump(comp, {&c1, &c2});
        QCOMPARE(readPipeString(pipeFd[0]), std::string("drag-payload"));
        QVERIFY(dndFinished);

        // Regression test: session lock must cancel an active drag even when focus clears.
        comp.injectPointerMotionAbsolute(20, 100.0, 100.0);
        comp.injectPointerButton(21, BTN_LEFT, true);
        pump(comp, {&c1, &c2});
        wl_data_source* src2 = wl_data_device_manager_create_data_source(c1.dataMgr);
        auto cleanupSrc2 = qScopeGuard([&]() {
            wl_data_source_destroy(src2);
        });
        wl_data_source_offer(src2, "text/plain");
        wl_data_device_start_drag(dev1, src2, w1.surface, nullptr, c1.lastButtonSerial);
        pump(comp, {&c1, &c2});
        QVERIFY(comp.dataDevice().isDragActive());

        // The indicator of a tab group is over the window of the other client. A drag there does not enter that window.
        TabIndicatorConfig chips;
        chips.style = TabIndicatorStyle::Chips;
        chips.edge = TabIndicatorEdge::Top;
        comp.setTabIndicatorConfig(chips);
        QVERIFY(comp.setViewGeometry(v1, RectI{450, 100, 300, 180}));
        const TabGroupId group = comp.createTabGroup(v1);
        QVERIFY(comp.addViewToTabGroup(group, vDrag));
        comp.raiseView(v1);
        RectI bar;
        std::vector<RectI> segments;
        QVERIFY(comp.computeTabIndicatorLayout(group, bar, segments));
        const double chipX = segments[1].x + segments[1].width / 2.0;
        dst.entered = false;
        comp.injectPointerMotionAbsolute(22, chipX, bar.y + bar.height / 2.0);
        pump(comp, {&c1, &c2});
        QVERIFY(!dst.entered);
        comp.injectPointerMotionAbsolute(23, chipX, 50.0);
        pump(comp, {&c1, &c2});
        QVERIFY(dst.entered);
        comp.setSessionLocked(true);
        QVERIFY(!comp.dataDevice().isDragActive());
        comp.setSessionLocked(false);
        comp.injectPointerButton(22, BTN_LEFT, false);
    }

    void testForeignToplevelListManagerAndSecurityContext()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        OutputSpec outSpec;
        outSpec.name = "HEADLESS-1";
        outSpec.width = 1000;
        outSpec.height = 700;

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{outSpec})));
        auto cleanupComp = qScopeGuard([&]() {
            comp.shutdown();
        });

        ClientConn app;
        ClientConn panel;
        QVERIFY(app.connect(comp.display().socketName()));
        QVERIFY(panel.connect(comp.display().socketName()));
        pump(comp, {&app, &panel});

        // Bind ext_foreign_toplevel_list_v1 and zwlr_foreign_toplevel_manager_v1 on panel.
        struct PanelTrack
        {
            ext_foreign_toplevel_handle_v1* extHandle = nullptr;
            std::string extTitle;
            std::string extAppId;
            std::string extId;
            bool extClosed = false;
            bool extFinished = false;

            zwlr_foreign_toplevel_handle_v1* wlrHandle = nullptr;
            std::string wlrTitle;
            std::string wlrAppId;
            bool wlrMaximized = false;
            bool wlrMinimized = false;
            bool wlrFullscreen = false;
            bool wlrClosed = false;
            bool wlrFinished = false;
        } tr;

        // Manually bind via second registry on panel so listeners attach immediately.
        struct RegBind
        {
            ext_foreign_toplevel_list_v1* extList = nullptr;
            zwlr_foreign_toplevel_manager_v1* wlrMgr = nullptr;
            PanelTrack* tr = nullptr;
        } rb{nullptr, nullptr, &tr};

        static const ext_foreign_toplevel_handle_v1_listener kExtHandleL = {
            .closed =
                [](void* d, ext_foreign_toplevel_handle_v1*) {
                    static_cast<PanelTrack*>(d)->extClosed = true;
                },
            .done = [](void*, ext_foreign_toplevel_handle_v1*) { },
            .title =
                [](void* d, ext_foreign_toplevel_handle_v1*, const char* t) {
                    static_cast<PanelTrack*>(d)->extTitle = t;
                },
            .app_id =
                [](void* d, ext_foreign_toplevel_handle_v1*, const char* a) {
                    static_cast<PanelTrack*>(d)->extAppId = a;
                },
            .identifier =
                [](void* d, ext_foreign_toplevel_handle_v1*, const char* i) {
                    static_cast<PanelTrack*>(d)->extId = i;
                },
        };
        static const ext_foreign_toplevel_list_v1_listener kExtListL = {
            .toplevel =
                [](void* d, ext_foreign_toplevel_list_v1*, ext_foreign_toplevel_handle_v1* h) {
                    auto* p = static_cast<PanelTrack*>(d);
                    p->extHandle = h;
                    ext_foreign_toplevel_handle_v1_add_listener(h, &kExtHandleL, p);
                },
            .finished =
                [](void* d, ext_foreign_toplevel_list_v1*) {
                    static_cast<PanelTrack*>(d)->extFinished = true;
                },
        };
        static const zwlr_foreign_toplevel_handle_v1_listener kWlrHandleL = {
            .title =
                [](void* d, zwlr_foreign_toplevel_handle_v1*, const char* t) {
                    static_cast<PanelTrack*>(d)->wlrTitle = t;
                },
            .app_id =
                [](void* d, zwlr_foreign_toplevel_handle_v1*, const char* a) {
                    static_cast<PanelTrack*>(d)->wlrAppId = a;
                },
            .output_enter = [](void*, zwlr_foreign_toplevel_handle_v1*, wl_output*) { },
            .output_leave = [](void*, zwlr_foreign_toplevel_handle_v1*, wl_output*) { },
            .state =
                [](void* d, zwlr_foreign_toplevel_handle_v1*, wl_array* arr) {
                    auto* p = static_cast<PanelTrack*>(d);
                    p->wlrMaximized = false;
                    p->wlrMinimized = false;
                    p->wlrFullscreen = false;
                    const auto* elems = static_cast<const std::uint32_t*>(arr->data);
                    const std::size_t n = arr->size / sizeof(std::uint32_t);
                    for (std::size_t i = 0; i < n; ++i) {
                        if (elems[i] == ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MAXIMIZED) {
                            p->wlrMaximized = true;
                        } else if (elems[i] == ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MINIMIZED) {
                            p->wlrMinimized = true;
                        } else if (elems[i] == ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_FULLSCREEN) {
                            p->wlrFullscreen = true;
                        }
                    }
                },
            .done = [](void*, zwlr_foreign_toplevel_handle_v1*) { },
            .closed =
                [](void* d, zwlr_foreign_toplevel_handle_v1*) {
                    static_cast<PanelTrack*>(d)->wlrClosed = true;
                },
            .parent = [](void*, zwlr_foreign_toplevel_handle_v1*, zwlr_foreign_toplevel_handle_v1*) { },
        };
        static const zwlr_foreign_toplevel_manager_v1_listener kWlrMgrL = {
            .toplevel =
                [](void* d, zwlr_foreign_toplevel_manager_v1*, zwlr_foreign_toplevel_handle_v1* h) {
                    auto* p = static_cast<PanelTrack*>(d);
                    p->wlrHandle = h;
                    zwlr_foreign_toplevel_handle_v1_add_listener(h, &kWlrHandleL, p);
                },
            .finished =
                [](void* d, zwlr_foreign_toplevel_manager_v1*) {
                    static_cast<PanelTrack*>(d)->wlrFinished = true;
                },
        };

        wl_registry* reg2 = wl_display_get_registry(panel.dpy);
        static const wl_registry_listener kReg2L = {
            .global =
                [](void* d, wl_registry* r, std::uint32_t name, const char* iface, std::uint32_t ver) {
                    auto* b = static_cast<RegBind*>(d);
                    if (std::string_view(iface) == ext_foreign_toplevel_list_v1_interface.name) {
                        b->extList = static_cast<ext_foreign_toplevel_list_v1*>(
                            wl_registry_bind(r, name, &ext_foreign_toplevel_list_v1_interface, 1));
                        ext_foreign_toplevel_list_v1_add_listener(b->extList, &kExtListL, b->tr);
                    } else if (std::string_view(iface) == zwlr_foreign_toplevel_manager_v1_interface.name) {
                        b->wlrMgr = static_cast<zwlr_foreign_toplevel_manager_v1*>(
                            wl_registry_bind(r, name, &zwlr_foreign_toplevel_manager_v1_interface, std::min(ver, 3u)));
                        zwlr_foreign_toplevel_manager_v1_add_listener(b->wlrMgr, &kWlrMgrL, b->tr);
                    }
                },
            .global_remove = [](void*, wl_registry*, std::uint32_t) { },
        };
        wl_registry_add_listener(reg2, &kReg2L, &rb);
        auto cleanupPanel = qScopeGuard([&]() {
            if (tr.extHandle) {
                ext_foreign_toplevel_handle_v1_destroy(tr.extHandle);
            }
            if (tr.wlrHandle) {
                zwlr_foreign_toplevel_handle_v1_destroy(tr.wlrHandle);
            }
            if (rb.extList) {
                ext_foreign_toplevel_list_v1_destroy(rb.extList);
            }
            if (rb.wlrMgr) {
                zwlr_foreign_toplevel_manager_v1_destroy(rb.wlrMgr);
            }
            wl_registry_destroy(reg2);
        });
        pump(comp, {&app, &panel});
        QVERIFY(rb.extList != nullptr);
        QVERIFY(rb.wlrMgr != nullptr);

        // Map a toplevel window with title and app_id.
        ToplevelClient win;
        win.create(app);
        xdg_toplevel_set_title(win.toplevel, "Terminal");
        xdg_toplevel_set_app_id(win.toplevel, "org.phosphor.afterglow");
        wl_surface_commit(win.surface);
        pump(comp, {&app, &panel});
        ShmBuf buf;
        QVERIFY(buf.create(app.shm, 400, 300));
        xdg_surface_ack_configure(win.xdgSurf, win.configuredSerial);
        wl_surface_attach(win.surface, buf.buffer, 0, 0);
        wl_surface_commit(win.surface);
        pump(comp, {&app, &panel});

        QVERIFY(tr.extHandle != nullptr);
        QVERIFY(tr.wlrHandle != nullptr);
        QVERIFY(!tr.extId.empty());
        QCOMPARE(comp.views().ids().size(), std::size_t{1});
        const ViewId mappedView = comp.views().ids().front();
        QCOMPARE(tr.extId, comp.views().cold(mappedView)->stableId);
        QCOMPARE(comp.foreignToplevelIdForView(mappedView), std::string_view(tr.extId));
        QCOMPARE(comp.viewIdFromForeignIdentifier(tr.extId), mappedView);
        QCOMPARE(tr.extTitle, std::string("Terminal"));
        QCOMPARE(tr.extAppId, std::string("org.phosphor.afterglow"));
        QCOMPARE(tr.wlrTitle, std::string("Terminal"));
        QCOMPARE(tr.wlrAppId, std::string("org.phosphor.afterglow"));

        // Control the toplevel via zwlr_foreign_toplevel_handle_v1.
        zwlr_foreign_toplevel_handle_v1_set_maximized(tr.wlrHandle);
        pump(comp, {&app, &panel});
        QVERIFY(tr.wlrMaximized);
        QVERIFY(win.maximized);

        zwlr_foreign_toplevel_handle_v1_set_minimized(tr.wlrHandle);
        pump(comp, {&app, &panel});
        QVERIFY(tr.wlrMinimized);

        zwlr_foreign_toplevel_handle_v1_unset_minimized(tr.wlrHandle);
        zwlr_foreign_toplevel_handle_v1_set_fullscreen(tr.wlrHandle, nullptr);
        pump(comp, {&app, &panel});
        QVERIFY(!tr.wlrMinimized);
        QVERIFY(tr.wlrFullscreen);
        QVERIFY(win.fullscreen);

        zwlr_foreign_toplevel_handle_v1_close(tr.wlrHandle);
        pump(comp, {&app, &panel});
        QVERIFY(win.closeRequested);

        // Regression test: releasing wl_output on panel must not UAF on subsequent updates.
        QCOMPARE(panel.outputs.size(), std::size_t{1});
        wl_output_release(panel.outputs.front());
        panel.outputs.clear();
        pump(comp, {&app, &panel});
        comp.foreignToplevel().onOutputsChanged();
        pump(comp, {&app, &panel});

        // Unmap and remap -> closed sent, and remapped session receives a distinct identifier.
        const std::string firstExtId = tr.extId;
        wl_surface_attach(win.surface, nullptr, 0, 0);
        wl_surface_commit(win.surface);
        pump(comp, {&app, &panel});
        QVERIFY(tr.extClosed);
        QVERIFY(tr.wlrClosed);

        ext_foreign_toplevel_handle_v1_destroy(tr.extHandle);
        tr.extHandle = nullptr;
        zwlr_foreign_toplevel_handle_v1_destroy(tr.wlrHandle);
        tr.wlrHandle = nullptr;
        tr.extClosed = false;
        tr.wlrClosed = false;
        tr.extId.clear();
        wl_surface_commit(win.surface);
        pump(comp, {&app, &panel});
        xdg_surface_ack_configure(win.xdgSurf, win.configuredSerial);
        wl_surface_attach(win.surface, buf.buffer, 0, 0);
        wl_surface_commit(win.surface);
        pump(comp, {&app, &panel});
        QVERIFY(tr.extHandle != nullptr);
        QVERIFY(!tr.extId.empty());
        QVERIFY(tr.extId != firstExtId);
        QCOMPARE(tr.extId, comp.views().cold(mappedView)->stableId);
        QCOMPARE(comp.foreignToplevelIdForView(mappedView), std::string_view(tr.extId));
        QCOMPARE(comp.viewIdFromForeignIdentifier(tr.extId), mappedView);

        // Stop both managers cleanly.
        ext_foreign_toplevel_list_v1_stop(rb.extList);
        zwlr_foreign_toplevel_manager_v1_stop(rb.wlrMgr);
        pump(comp, {&app, &panel});
        QVERIFY(tr.extFinished);
        QVERIFY(tr.wlrFinished);

        // Sandboxed client via wp_security_context_v1 sees ext_foreign_toplevel_list_v1
        // but is denied privileged Phase 7b globals.
        QVERIFY(panel.securityCtxMgr != nullptr);
        const QString sandboxSockPath = env.dir.path() + QStringLiteral("/sandbox7b.sock");
        int listenFd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        int closePipe[2] = {-1, -1};
        int clientFd = -1;
        wp_security_context_v1* secCtx = nullptr;
        auto cleanupSandbox = qScopeGuard([&]() {
            if (secCtx) {
                wp_security_context_v1_destroy(secCtx);
            }
            if (listenFd >= 0) {
                ::close(listenFd);
            }
            if (closePipe[0] >= 0) {
                ::close(closePipe[0]);
            }
            if (closePipe[1] >= 0) {
                ::close(closePipe[1]);
            }
            if (clientFd >= 0) {
                ::close(clientFd);
            }
        });
        QVERIFY(listenFd >= 0);
        sockaddr_un sun{};
        sun.sun_family = AF_UNIX;
        const QByteArray sockBytes = sandboxSockPath.toUtf8();
        QVERIFY(static_cast<std::size_t>(sockBytes.size()) < sizeof(sun.sun_path));
        std::memcpy(sun.sun_path, sockBytes.constData(), static_cast<std::size_t>(sockBytes.size()) + 1);
        QCOMPARE(::bind(listenFd, reinterpret_cast<sockaddr*>(&sun), sizeof(sun)), 0);
        QCOMPARE(::listen(listenFd, 4), 0);
        QCOMPARE(::pipe2(closePipe, O_CLOEXEC), 0);

        secCtx = wp_security_context_manager_v1_create_listener(panel.securityCtxMgr, listenFd, closePipe[0]);
        wp_security_context_v1_set_sandbox_engine(secCtx, "flatpak");
        wp_security_context_v1_set_app_id(secCtx, "org.example.Sandboxed");
        wp_security_context_v1_commit(secCtx);
        pump(comp, {&panel});

        clientFd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        QVERIFY(clientFd >= 0);
        QCOMPARE(::connect(clientFd, reinterpret_cast<sockaddr*>(&sun), sizeof(sun)), 0);
        ClientConn sandboxed;
        sandboxed.bindExtraGlobals = false;
        QVERIFY(sandboxed.connectFd(clientFd));
        clientFd = -1; // Owned by sandboxed.dpy now.
        pump(comp, {&panel, &sandboxed});

        QVERIFY(sandboxed.sawExtForeign);
        QVERIFY(!sandboxed.sawWlrForeign);
        QVERIFY(!sandboxed.sawWlrDataCtrl);
        QVERIFY(!sandboxed.sawExtDataCtrl);
        QVERIFY(!sandboxed.sawWlrOutputMgr);
        QVERIFY(!sandboxed.sawWlrOutputPower);
        QVERIFY(!sandboxed.sawWlrGamma);
    }

    void testExtWorkspaceProtocol()
    {
#ifndef PHOSPHOR_HAVE_EXT_WORKSPACE
        QSKIP("ext-workspace-v1 not available in system wayland-protocols");
#else
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        OutputSpec outSpec;
        outSpec.name = "HEADLESS-1";
        outSpec.width = 800;
        outSpec.height = 600;

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{outSpec})));
        auto cleanupComp = qScopeGuard([&]() {
            comp.shutdown();
        });

        ClientConn bar;
        QVERIFY(bar.connect(comp.display().socketName()));
        pump(comp, {&bar});

        struct WsInfo
        {
            ext_workspace_handle_v1* handle = nullptr;
            std::string id;
            std::string name;
            std::uint32_t state = 0;
            bool removed = false;
        };
        struct BarTrack
        {
            ext_workspace_manager_v1* mgr = nullptr;
            ext_workspace_group_handle_v1* group = nullptr;
            std::vector<std::unique_ptr<WsInfo>> workspaces;
            int doneCount = 0;
            bool finished = false;
        } bt;

        static const ext_workspace_group_handle_v1_listener kGrpL = {
            .capabilities = [](void*, ext_workspace_group_handle_v1*, std::uint32_t) { },
            .output_enter = [](void*, ext_workspace_group_handle_v1*, wl_output*) { },
            .output_leave = [](void*, ext_workspace_group_handle_v1*, wl_output*) { },
            .workspace_enter = [](void*, ext_workspace_group_handle_v1*, ext_workspace_handle_v1*) { },
            .workspace_leave = [](void*, ext_workspace_group_handle_v1*, ext_workspace_handle_v1*) { },
            .removed = [](void*, ext_workspace_group_handle_v1*) { },
        };
        static const ext_workspace_handle_v1_listener kWsL = {
            .id =
                [](void* d, ext_workspace_handle_v1*, const char* id) {
                    static_cast<WsInfo*>(d)->id = id;
                },
            .name =
                [](void* d, ext_workspace_handle_v1*, const char* n) {
                    static_cast<WsInfo*>(d)->name = n;
                },
            .coordinates = [](void*, ext_workspace_handle_v1*, wl_array*) { },
            .state =
                [](void* d, ext_workspace_handle_v1*, std::uint32_t s) {
                    static_cast<WsInfo*>(d)->state = s;
                },
            .capabilities = [](void*, ext_workspace_handle_v1*, std::uint32_t) { },
            .removed =
                [](void* d, ext_workspace_handle_v1*) {
                    static_cast<WsInfo*>(d)->removed = true;
                },
        };
        static const ext_workspace_manager_v1_listener kMgrL = {
            .workspace_group =
                [](void* d, ext_workspace_manager_v1*, ext_workspace_group_handle_v1* g) {
                    auto* b = static_cast<BarTrack*>(d);
                    b->group = g;
                    ext_workspace_group_handle_v1_add_listener(g, &kGrpL, b);
                },
            .workspace =
                [](void* d, ext_workspace_manager_v1*, ext_workspace_handle_v1* w) {
                    auto* b = static_cast<BarTrack*>(d);
                    auto info = std::make_unique<WsInfo>();
                    info->handle = w;
                    WsInfo* raw = info.get();
                    b->workspaces.push_back(std::move(info));
                    ext_workspace_handle_v1_add_listener(w, &kWsL, raw);
                },
            .done =
                [](void* d, ext_workspace_manager_v1*) {
                    ++static_cast<BarTrack*>(d)->doneCount;
                },
            .finished =
                [](void* d, ext_workspace_manager_v1*) {
                    static_cast<BarTrack*>(d)->finished = true;
                },
        };

        wl_registry* reg2 = wl_display_get_registry(bar.dpy);
        static const wl_registry_listener kReg2L = {
            .global =
                [](void* d, wl_registry* r, std::uint32_t name, const char* iface, std::uint32_t) {
                    auto* b = static_cast<BarTrack*>(d);
                    if (std::string_view(iface) == ext_workspace_manager_v1_interface.name) {
                        b->mgr = static_cast<ext_workspace_manager_v1*>(
                            wl_registry_bind(r, name, &ext_workspace_manager_v1_interface, 1));
                        ext_workspace_manager_v1_add_listener(b->mgr, &kMgrL, b);
                    }
                },
            .global_remove = [](void*, wl_registry*, std::uint32_t) { },
        };
        wl_registry_add_listener(reg2, &kReg2L, &bt);
        auto cleanupBar = qScopeGuard([&]() {
            for (auto& w : bt.workspaces) {
                if (w && w->handle) {
                    ext_workspace_handle_v1_destroy(w->handle);
                }
            }
            if (bt.group) {
                ext_workspace_group_handle_v1_destroy(bt.group);
            }
            if (bt.mgr) {
                ext_workspace_manager_v1_destroy(bt.mgr);
            }
            wl_registry_destroy(reg2);
        });
        pump(comp, {&bar});

        QVERIFY(bt.mgr != nullptr);
        QVERIFY(bt.group != nullptr);
        QCOMPARE(bt.workspaces.size(), std::size_t{1});
        QVERIFY((bt.workspaces[0]->state & EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE) != 0);
        QVERIFY(bt.doneCount >= 1);

        // Create a second workspace via protocol commit.
        ext_workspace_group_handle_v1_create_workspace(bt.group, "Dev");
        ext_workspace_manager_v1_commit(bt.mgr);
        pump(comp, {&bar});
        QCOMPARE(bt.workspaces.size(), std::size_t{2});
        QCOMPARE(bt.workspaces[1]->name, std::string("Dev"));

        // Activate workspace 2 via protocol commit.
        ext_workspace_handle_v1_activate(bt.workspaces[1]->handle);
        ext_workspace_manager_v1_commit(bt.mgr);
        pump(comp, {&bar});
        QVERIFY((bt.workspaces[1]->state & EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE) != 0);
        QVERIFY((bt.workspaces[0]->state & EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE) == 0);

        // Remove workspace 1 via protocol commit.
        ext_workspace_handle_v1_remove(bt.workspaces[0]->handle);
        ext_workspace_manager_v1_commit(bt.mgr);
        pump(comp, {&bar});
        QVERIFY(bt.workspaces[0]->removed);
        QCOMPARE(comp.orderedWorkspaces().size(), std::size_t{1});

        ext_workspace_manager_v1_stop(bt.mgr);
        pump(comp, {&bar});
        QVERIFY(bt.finished);
#endif
    }

    void testOutputManagementAtomicAndStoredConfig()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());
        const std::filesystem::path cfgPath = (env.dir.path() + QStringLiteral("/outputs.json")).toStdString();

        OutputSpec dp1;
        dp1.name = "DP-1";
        dp1.width = 1920;
        dp1.height = 1080;
        dp1.refreshMilliHz = 60000;
        dp1.make = "Acme";
        dp1.model = "MonitorA";
        dp1.serial = "SN-001";

        OutputSpec hdmi1;
        hdmi1.name = "HDMI-A-1";
        hdmi1.width = 1280;
        hdmi1.height = 720;
        hdmi1.x = 1920;
        hdmi1.scale = 1.5;
        hdmi1.make = "Acme";
        hdmi1.model = "MonitorB";
        hdmi1.serial = "SN-002";

        {
            Compositor comp;
            comp.setOutputConfigPath(cfgPath);
            QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{dp1, hdmi1})));
            auto cleanupComp = qScopeGuard([&]() {
                comp.shutdown();
            });

            ClientConn randr;
            QVERIFY(randr.connect(comp.display().socketName()));
            pump(comp, {&randr});

            struct HeadInfo
            {
                zwlr_output_head_v1* head = nullptr;
                std::string name;
                std::vector<zwlr_output_mode_v1*> modes;
                bool enabled = false;
                bool adaptiveSync = false;
            };
            struct MgrTrack
            {
                zwlr_output_manager_v1* mgr = nullptr;
                std::vector<std::unique_ptr<HeadInfo>> heads;
                std::uint32_t serial = 0;
            } mt;

            static const zwlr_output_mode_v1_listener kModeL = {
                .size = [](void*, zwlr_output_mode_v1*, std::int32_t, std::int32_t) { },
                .refresh = [](void*, zwlr_output_mode_v1*, std::int32_t) { },
                .preferred = [](void*, zwlr_output_mode_v1*) { },
                .finished = [](void*, zwlr_output_mode_v1*) { },
            };
            static const zwlr_output_head_v1_listener kHeadL = {
                .name =
                    [](void* d, zwlr_output_head_v1*, const char* n) {
                        static_cast<HeadInfo*>(d)->name = n;
                    },
                .description = [](void*, zwlr_output_head_v1*, const char*) { },
                .physical_size = [](void*, zwlr_output_head_v1*, std::int32_t, std::int32_t) { },
                .mode =
                    [](void* d, zwlr_output_head_v1*, zwlr_output_mode_v1* m) {
                        auto* h = static_cast<HeadInfo*>(d);
                        h->modes.push_back(m);
                        zwlr_output_mode_v1_add_listener(m, &kModeL, nullptr);
                    },
                .enabled =
                    [](void* d, zwlr_output_head_v1*, std::int32_t e) {
                        static_cast<HeadInfo*>(d)->enabled = (e != 0);
                    },
                .current_mode = [](void*, zwlr_output_head_v1*, zwlr_output_mode_v1*) { },
                .position = [](void*, zwlr_output_head_v1*, std::int32_t, std::int32_t) { },
                .transform = [](void*, zwlr_output_head_v1*, std::int32_t) { },
                .scale = [](void*, zwlr_output_head_v1*, wl_fixed_t) { },
                .finished = [](void*, zwlr_output_head_v1*) { },
                .make = [](void*, zwlr_output_head_v1*, const char*) { },
                .model = [](void*, zwlr_output_head_v1*, const char*) { },
                .serial_number = [](void*, zwlr_output_head_v1*, const char*) { },
                .adaptive_sync =
                    [](void* d, zwlr_output_head_v1*, std::uint32_t st) {
                        static_cast<HeadInfo*>(d)->adaptiveSync =
                            (st == ZWLR_OUTPUT_HEAD_V1_ADAPTIVE_SYNC_STATE_ENABLED);
                    },
            };
            static const zwlr_output_manager_v1_listener kMgrL = {
                .head =
                    [](void* d, zwlr_output_manager_v1*, zwlr_output_head_v1* h) {
                        auto* m = static_cast<MgrTrack*>(d);
                        auto hi = std::make_unique<HeadInfo>();
                        hi->head = h;
                        HeadInfo* raw = hi.get();
                        m->heads.push_back(std::move(hi));
                        zwlr_output_head_v1_add_listener(h, &kHeadL, raw);
                    },
                .done =
                    [](void* d, zwlr_output_manager_v1*, std::uint32_t s) {
                        static_cast<MgrTrack*>(d)->serial = s;
                    },
                .finished = [](void*, zwlr_output_manager_v1*) { },
            };

            wl_registry* reg2 = wl_display_get_registry(randr.dpy);
            static const wl_registry_listener kReg2L = {
                .global =
                    [](void* d, wl_registry* r, std::uint32_t name, const char* iface, std::uint32_t ver) {
                        auto* m = static_cast<MgrTrack*>(d);
                        if (std::string_view(iface) == zwlr_output_manager_v1_interface.name) {
                            m->mgr = static_cast<zwlr_output_manager_v1*>(
                                wl_registry_bind(r, name, &zwlr_output_manager_v1_interface, std::min(ver, 4u)));
                            zwlr_output_manager_v1_add_listener(m->mgr, &kMgrL, m);
                        }
                    },
                .global_remove = [](void*, wl_registry*, std::uint32_t) { },
            };
            wl_registry_add_listener(reg2, &kReg2L, &mt);
            auto cleanupRandr = qScopeGuard([&]() {
                for (auto& h : mt.heads) {
                    if (h) {
                        for (zwlr_output_mode_v1* m : h->modes) {
                            zwlr_output_mode_v1_release(m);
                        }
                        if (h->head) {
                            zwlr_output_head_v1_release(h->head);
                        }
                    }
                }
                if (mt.mgr) {
                    zwlr_output_manager_v1_destroy(mt.mgr);
                }
                wl_registry_destroy(reg2);
            });
            pump(comp, {&randr});

            QVERIFY(mt.mgr != nullptr);
            QCOMPARE(mt.heads.size(), std::size_t{2});
            QVERIFY(mt.serial != 0);

            HeadInfo* dpHead = nullptr;
            HeadInfo* hdmiHead = nullptr;
            for (auto& h : mt.heads) {
                if (h->name == "DP-1") {
                    dpHead = h.get();
                } else if (h->name == "HDMI-A-1") {
                    hdmiHead = h.get();
                }
            }
            QVERIFY(dpHead != nullptr && hdmiHead != nullptr);

            struct CfgRes
            {
                int succeeded = 0;
                int failed = 0;
                int cancelled = 0;
            };
            static const zwlr_output_configuration_v1_listener kCfgL = {
                .succeeded =
                    [](void* d, zwlr_output_configuration_v1*) {
                        ++static_cast<CfgRes*>(d)->succeeded;
                    },
                .failed =
                    [](void* d, zwlr_output_configuration_v1*) {
                        ++static_cast<CfgRes*>(d)->failed;
                    },
                .cancelled =
                    [](void* d, zwlr_output_configuration_v1*) {
                        ++static_cast<CfgRes*>(d)->cancelled;
                    },
            };

            // 1. Atomic test with out-of-range scale fails and mutates nothing.
            {
                CfgRes res{};
                zwlr_output_configuration_v1* cfg = zwlr_output_manager_v1_create_configuration(mt.mgr, mt.serial);
                zwlr_output_configuration_v1_add_listener(cfg, &kCfgL, &res);
                zwlr_output_configuration_head_v1* ch1 = zwlr_output_configuration_v1_enable_head(cfg, dpHead->head);
                zwlr_output_configuration_head_v1_set_scale(ch1, wl_fixed_from_double(0.05));
                zwlr_output_configuration_v1_disable_head(cfg, hdmiHead->head);
                auto cleanupCfg = qScopeGuard([&]() {
                    zwlr_output_configuration_head_v1_destroy(ch1);
                    zwlr_output_configuration_v1_destroy(cfg);
                });
                zwlr_output_configuration_v1_test(cfg);
                pump(comp, {&randr});
                QCOMPARE(res.failed, 1);
                QCOMPARE(res.succeeded, 0);
                const OutputHot* const hh = comp.outputs().hot(comp.outputByName("HDMI-A-1"));
                QVERIFY(hh != nullptr && hh->enabled);
            }

            // XWayland hears of the outputs once per apply, and only of the applied state. The
            // apply below moves the 1.5 scale from HDMI-A-1 to DP-1: a report between its steps
            // would see a scale of 1 and resize every X11 window for nothing.
            struct OutputReports
            {
                Compositor* comp = nullptr;
                std::vector<double> maxScales;
            } reports;
            reports.comp = &comp;
            XwaylandHooks hooks{};
            hooks.userData = &reports;
            hooks.onOutputsChanged = [](void* d) {
                auto* const self = static_cast<OutputReports*>(d);
                double maxScale = 0.0;
                self->comp->outputs().forEach([&](OutputId, const OutputHot& oh, const OutputCold&) {
                    if (oh.enabled) {
                        maxScale = std::max(maxScale, oh.fractionalScale);
                    }
                });
                self->maxScales.push_back(maxScale);
            };
            comp.setXwaylandHooks(hooks);
            auto clearHooks = qScopeGuard([&]() {
                comp.setXwaylandHooks(XwaylandHooks{});
            });

            // 2. Valid atomic apply commits DP-1 changes + disables HDMI-A-1 + saves profile.
            const std::uint32_t oldSerial = mt.serial;
            {
                CfgRes res{};
                zwlr_output_configuration_v1* cfg = zwlr_output_manager_v1_create_configuration(mt.mgr, oldSerial);
                zwlr_output_configuration_v1_add_listener(cfg, &kCfgL, &res);
                zwlr_output_configuration_head_v1* ch1 = zwlr_output_configuration_v1_enable_head(cfg, dpHead->head);
                zwlr_output_configuration_head_v1_set_custom_mode(ch1, 2560, 1440, 120000);
                zwlr_output_configuration_head_v1_set_scale(ch1, wl_fixed_from_double(1.5));
                zwlr_output_configuration_head_v1_set_position(ch1, 100, 50);
                zwlr_output_configuration_head_v1_set_transform(ch1, WL_OUTPUT_TRANSFORM_90);
                zwlr_output_configuration_head_v1_set_adaptive_sync(ch1,
                                                                    ZWLR_OUTPUT_HEAD_V1_ADAPTIVE_SYNC_STATE_ENABLED);
                zwlr_output_configuration_v1_disable_head(cfg, hdmiHead->head);
                auto cleanupCfg = qScopeGuard([&]() {
                    zwlr_output_configuration_head_v1_destroy(ch1);
                    zwlr_output_configuration_v1_destroy(cfg);
                });
                zwlr_output_configuration_v1_apply(cfg);
                pump(comp, {&randr});
                QCOMPARE(res.succeeded, 1);
                QVERIFY(mt.serial != oldSerial);

                const OutputHot* const dh = comp.outputs().hot(comp.outputByName("DP-1"));
                const OutputHot* const hh = comp.outputs().hot(comp.outputByName("HDMI-A-1"));
                QVERIFY(dh != nullptr && hh != nullptr);
                QCOMPARE(dh->pixelWidth, 2560);
                QCOMPARE(dh->pixelHeight, 1440);
                QCOMPARE(dh->refreshMilliHz, 120000);
                QCOMPARE(dh->transform, static_cast<std::int32_t>(WL_OUTPUT_TRANSFORM_90));
                QCOMPARE(dh->logicalGeometry.x, 100);
                QCOMPARE(dh->logicalGeometry.y, 50);
                QVERIFY(dh->adaptiveSync);
                QVERIFY(!hh->enabled);
                QCOMPARE(reports.maxScales, (std::vector<double>{1.5}));
            }

            // 3. Stale serial configuration is cancelled.
            {
                CfgRes res{};
                zwlr_output_configuration_v1* cfg = zwlr_output_manager_v1_create_configuration(mt.mgr, oldSerial);
                zwlr_output_configuration_v1_add_listener(cfg, &kCfgL, &res);
                auto cleanupCfg = qScopeGuard([&]() {
                    zwlr_output_configuration_v1_destroy(cfg);
                });
                zwlr_output_configuration_v1_test(cfg);
                pump(comp, {&randr});
                QCOMPARE(res.cancelled, 1);
            }
        }

        // 4. Fresh compositor loading outputs.json restores the saved monitor-set profile.
        {
            Compositor comp2;
            comp2.setOutputConfigPath(cfgPath);
            QVERIFY(comp2.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{dp1, hdmi1})));
            auto cleanupComp2 = qScopeGuard([&]() {
                comp2.shutdown();
            });

            // The stored profile applies as one change too: XWayland hears of it once.
            int outputReports = 0;
            XwaylandHooks hooks2{};
            hooks2.userData = &outputReports;
            hooks2.onOutputsChanged = [](void* d) {
                ++*static_cast<int*>(d);
            };
            comp2.setXwaylandHooks(hooks2);
            auto clearHooks2 = qScopeGuard([&]() {
                comp2.setXwaylandHooks(XwaylandHooks{});
            });
            QVERIFY(comp2.applyStoredOutputConfigForCurrentSet());
            QCOMPARE(outputReports, 1);
            const OutputHot* const dh = comp2.outputs().hot(comp2.outputByName("DP-1"));
            const OutputHot* const hh = comp2.outputs().hot(comp2.outputByName("HDMI-A-1"));
            QVERIFY(dh != nullptr && hh != nullptr);
            QCOMPARE(dh->pixelWidth, 2560);
            QCOMPARE(dh->pixelHeight, 1440);
            QCOMPARE(dh->refreshMilliHz, 120000);
            QCOMPARE(dh->transform, static_cast<std::int32_t>(WL_OUTPUT_TRANSFORM_90));
            QCOMPARE(dh->logicalGeometry.x, 100);
            QCOMPARE(dh->logicalGeometry.y, 50);
            QVERIFY(std::abs(dh->fractionalScale - 1.5) < 0.01);
            QVERIFY(dh->adaptiveSync);
            QVERIFY(!hh->enabled);
        }
    }

    void testOutputPowerAndGammaLutShaderFallback()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        OutputSpec outSpec;
        outSpec.name = "HEADLESS-1";
        outSpec.width = 400;
        outSpec.height = 300;

        GpuDevice gpu;
        if (!gpu.initVulkan(/*enableValidation=*/false)) {
            QSKIP("Vulkan GPU device unavailable");
        }
        Renderer renderer;
        QVERIFY(renderer.init(&gpu));

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{outSpec})));
        comp.setBackgroundColor({1.0f, 1.0f, 1.0f, 1.0f});
        renderer.attachCompositor(comp);

        const auto outIds = comp.outputs().ids();
        QVERIFY(!outIds.empty());
        const OutputId outId = outIds.front();
        renderer.onOutputAdded(outId, 400, 300);

        auto cleanup = qScopeGuard([&]() {
            renderer.detachCompositor(comp);
            comp.shutdown();
            renderer.shutdown();
            gpu.shutdown();
        });

        ClientConn c1;
        ClientConn c2;
        QVERIFY(c1.connect(comp.display().socketName()));
        QVERIFY(c2.connect(comp.display().socketName()));
        pump(comp, {&c1, &c2});
        QVERIFY(c1.wlrGammaMgr && c2.wlrGammaMgr && c1.wlrOutputPowerMgr);
        QVERIFY(!c1.outputs.empty() && !c2.outputs.empty());

        // 1. Baseline white frame.
        QVERIFY(renderer.renderFrame(comp, 1, /*forceRenderAll=*/true));
        QImage img;
        QVERIFY(renderer.captureOutput(comp, outId, img));
        QVERIFY(!img.isNull() && img.width() > 50 && img.height() > 50);
        const QRgb whitePx = img.pixel(50, 50);
        QVERIFY(qRed(whitePx) > 240 && qGreen(whitePx) > 240 && qBlue(whitePx) > 240);

        // 2. Acquire exclusive gamma control on c1. Competing c2 must receive failed.
        struct GammaTrack
        {
            std::uint32_t size = 0;
            bool failed = false;
        } g1, g2;
        static const zwlr_gamma_control_v1_listener kGammaL = {
            .gamma_size =
                [](void* d, zwlr_gamma_control_v1*, std::uint32_t sz) {
                    static_cast<GammaTrack*>(d)->size = sz;
                },
            .failed =
                [](void* d, zwlr_gamma_control_v1*) {
                    static_cast<GammaTrack*>(d)->failed = true;
                },
        };

        zwlr_gamma_control_v1* gc1 = zwlr_gamma_control_manager_v1_get_gamma_control(c1.wlrGammaMgr, c1.outputs[0]);
        zwlr_gamma_control_v1_add_listener(gc1, &kGammaL, &g1);
        zwlr_gamma_control_v1* gc2 = zwlr_gamma_control_manager_v1_get_gamma_control(c2.wlrGammaMgr, c2.outputs[0]);
        zwlr_gamma_control_v1_add_listener(gc2, &kGammaL, &g2);
        auto cleanupGamma = qScopeGuard([&]() {
            if (gc1) {
                zwlr_gamma_control_v1_destroy(gc1);
            }
            if (gc2) {
                zwlr_gamma_control_v1_destroy(gc2);
            }
        });
        pump(comp, {&c1, &c2});
        QCOMPARE(g1.size, WlrGammaControlGlobal::DefaultGammaSize);
        QVERIFY(!g1.failed);
        QVERIFY(g2.failed);

        // 3. Upload red-only gamma LUT (R=0xFFFF, G=0, B=0) and verify shader fallback pixels turn red.
        const std::size_t n = g1.size;
        std::vector<std::uint16_t> lut(n * 3, 0);
        for (std::size_t i = 0; i < n; ++i) {
            lut[i] = 0xFFFFu;
        }
        int gammaFd = ::memfd_create("phosphor-gamma", MFD_CLOEXEC);
        auto closeGammaFd = qScopeGuard([&]() {
            if (gammaFd >= 0) {
                ::close(gammaFd);
            }
        });
        QVERIFY(gammaFd >= 0);
        const std::size_t bytes = lut.size() * sizeof(std::uint16_t);
        QCOMPARE(::write(gammaFd, lut.data(), bytes), static_cast<ssize_t>(bytes));
        QCOMPARE(::lseek(gammaFd, 0, SEEK_SET), static_cast<off_t>(0));
        zwlr_gamma_control_v1_set_gamma(gc1, gammaFd);
        ::close(gammaFd);
        gammaFd = -1;
        pump(comp, {&c1, &c2});

        QVERIFY(renderer.renderFrame(comp, 2, /*forceRenderAll=*/true));
        QVERIFY(renderer.captureOutput(comp, outId, img));
        QVERIFY(!img.isNull() && img.width() > 50 && img.height() > 50);
        const QRgb redPx = img.pixel(50, 50);
        QVERIFY2(qRed(redPx) > 240 && qGreen(redPx) < 15 && qBlue(redPx) < 15,
                 qPrintable(QStringLiteral("Expected red gamma pixel, got (%1,%2,%3)")
                                .arg(qRed(redPx))
                                .arg(qGreen(redPx))
                                .arg(qBlue(redPx))));

        // 4. DPMS OFF while gamma LUT with LUT[0] > 0 is active must still render pure black.
        struct PowerTrack
        {
            std::uint32_t mode = 99;
            bool failed = false;
        } pt;
        static const zwlr_output_power_v1_listener kPowL = {
            .mode =
                [](void* d, zwlr_output_power_v1*, std::uint32_t m) {
                    static_cast<PowerTrack*>(d)->mode = m;
                },
            .failed =
                [](void* d, zwlr_output_power_v1*) {
                    static_cast<PowerTrack*>(d)->failed = true;
                },
        };
        zwlr_output_power_v1* pwr = zwlr_output_power_manager_v1_get_output_power(c1.wlrOutputPowerMgr, c1.outputs[0]);
        zwlr_output_power_v1_add_listener(pwr, &kPowL, &pt);
        auto cleanupPwr = qScopeGuard([&]() {
            zwlr_output_power_v1_destroy(pwr);
        });
        pump(comp, {&c1});
        QCOMPARE(pt.mode, static_cast<std::uint32_t>(ZWLR_OUTPUT_POWER_V1_MODE_ON));

        zwlr_output_power_v1_set_mode(pwr, ZWLR_OUTPUT_POWER_V1_MODE_OFF);
        pump(comp, {&c1});
        QCOMPARE(pt.mode, static_cast<std::uint32_t>(ZWLR_OUTPUT_POWER_V1_MODE_OFF));
        QVERIFY(renderer.renderFrame(comp, 3, /*forceRenderAll=*/true));
        QVERIFY(renderer.captureOutput(comp, outId, img));
        const QRgb blackPx = img.pixel(50, 50);
        QVERIFY(qRed(blackPx) == 0 && qGreen(blackPx) == 0 && qBlue(blackPx) == 0);

        // The later request of the client wins, so input does not turn the output on any more.
        QVERIFY(comp.turnOutputOff(outId, /*wakesOnInput=*/true));
        zwlr_output_power_v1_set_mode(pwr, ZWLR_OUTPUT_POWER_V1_MODE_OFF);
        pump(comp, {&c1});
        comp.injectKey(1, KEY_A, true);
        comp.injectKey(1, KEY_A, false);
        QVERIFY(!comp.outputs().hot(outId)->powerOn);

        // DPMS ON restores the red LUT without re-uploading.
        zwlr_output_power_v1_set_mode(pwr, ZWLR_OUTPUT_POWER_V1_MODE_ON);
        pump(comp, {&c1});
        QCOMPARE(pt.mode, static_cast<std::uint32_t>(ZWLR_OUTPUT_POWER_V1_MODE_ON));
        QVERIFY(renderer.renderFrame(comp, 4, /*forceRenderAll=*/true));
        QVERIFY(renderer.captureOutput(comp, outId, img));
        const QRgb backRedPx = img.pixel(50, 50);
        QVERIFY(qRed(backRedPx) > 240 && qGreen(backRedPx) < 15 && qBlue(backRedPx) < 15);

        // 5. Destroying gc1 resets LUT to identity -> pixels return to white.
        zwlr_gamma_control_v1_destroy(gc1);
        gc1 = nullptr;
        pump(comp, {&c1, &c2});
        QVERIFY(renderer.renderFrame(comp, 5, /*forceRenderAll=*/true));
        QVERIFY(renderer.captureOutput(comp, outId, img));
        const QRgb restoredPx = img.pixel(50, 50);
        QVERIFY(qRed(restoredPx) > 240 && qGreen(restoredPx) > 240 && qBlue(restoredPx) > 240);
    }

    // A client made both outputs dark, and then its connection ends.
    void aDarkOutputOfALostClientWakesOnInput_data()
    {
        QTest::addColumn<bool>("destroysFirst");
        QTest::addColumn<bool>("anotherClientDecides");
        QTest::addColumn<bool>("wakes");
        QTest::newRow("the client is lost") << false << false << true;
        QTest::newRow("the client destroys its object first") << true << false << true;
        QTest::newRow("another client also turned it off") << false << true << false;
        QTest::newRow("another client also turned it off, and this one destroys its object") << true << true << false;
    }

    void aDarkOutputOfALostClientWakesOnInput()
    {
        QFETCH(const bool, destroysFirst);
        QFETCH(const bool, anotherClientDecides);
        QFETCH(const bool, wakes);
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());
        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(
            std::vector<OutputSpec>{{.name = "OUT-1", .width = 400, .height = 300},
                                    {.name = "OUT-2", .width = 400, .height = 300}})));
        const auto cleanup = qScopeGuard([&comp] {
            comp.shutdown();
        });
        const auto lit = [&comp] {
            return std::ranges::count_if(comp.outputs().ids(), [&comp](OutputId id) {
                return comp.outputs().hot(id)->powerOn;
            });
        };
        const auto type = [&comp] {
            comp.injectKey(1, KEY_A, true);
            comp.injectKey(1, KEY_A, false);
        };
        const auto powersOf = [](ClientConn& client) {
            std::vector<zwlr_output_power_v1*> powers;
            for (wl_output* const output : client.outputs) {
                powers.push_back(zwlr_output_power_manager_v1_get_output_power(client.wlrOutputPowerMgr, output));
            }
            return powers;
        };
        const auto turnOff = [](const std::vector<zwlr_output_power_v1*>& powers) {
            for (zwlr_output_power_v1* const power : powers) {
                zwlr_output_power_v1_set_mode(power, ZWLR_OUTPUT_POWER_V1_MODE_OFF);
            }
        };

        ClientConn other;
        QVERIFY(other.connect(comp.display().socketName()));
        auto client = std::make_unique<ClientConn>();
        QVERIFY(client->connect(comp.display().socketName()));
        pump(comp, {&other, client.get()});
        const std::vector<zwlr_output_power_v1*> powers = powersOf(*client);
        const std::vector<zwlr_output_power_v1*> otherPowers = powersOf(other);
        const auto destroyAll = [](const std::vector<zwlr_output_power_v1*>& objects) {
            std::ranges::for_each(objects, zwlr_output_power_v1_destroy);
        };
        const auto otherGuard = qScopeGuard([&] {
            destroyAll(otherPowers);
        });
        QCOMPARE(powers.size(), std::size_t(2));
        turnOff(powers);
        pump(comp, {client.get()});
        QCOMPARE(lit(), 0);
        if (anotherClientDecides) {
            turnOff(otherPowers);
            pump(comp, {&other});
        }

        // While a client is there, it decides.
        type();
        QCOMPARE(lit(), 0);

        if (destroysFirst) {
            destroyAll(powers);
            pump(comp, {client.get()});
        } else {
            // Only the memory here. The compositor gets no request.
            for (zwlr_output_power_v1* const power : powers) {
                wl_proxy_destroy(reinterpret_cast<wl_proxy*>(power));
            }
        }
        client.reset();
        pump(comp, {&other});
        // The end of the client itself turns nothing on.
        QCOMPARE(lit(), 0);
        type();
        QCOMPARE(lit(), wakes ? 2 : 0);
    }

    // Two clients made the output dark. The later one leaves first, as a command line tool does.
    void aDarkOutputWaitsForEachClientThatHoldsIt()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());
        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(
            std::vector<OutputSpec>{{.name = "OUT-1", .width = 400, .height = 300}})));
        const auto cleanup = qScopeGuard([&comp] {
            comp.shutdown();
        });
        const OutputId output = comp.outputByName("OUT-1");
        ClientConn client;
        QVERIFY(client.connect(comp.display().socketName()));
        pump(comp, {&client});
        const auto turnOff = [&] {
            zwlr_output_power_v1* const power =
                zwlr_output_power_manager_v1_get_output_power(client.wlrOutputPowerMgr, client.outputs.front());
            zwlr_output_power_v1_set_mode(power, ZWLR_OUTPUT_POWER_V1_MODE_OFF);
            pump(comp, {&client});
            return power;
        };
        const auto wakes = [&] {
            pump(comp, {&client});
            comp.injectKey(1, KEY_A, true);
            comp.injectKey(1, KEY_A, false);
            return comp.outputs().hot(output)->powerOn;
        };
        zwlr_output_power_v1* const first = turnOff();
        zwlr_output_power_v1* const second = turnOff();
        zwlr_output_power_v1_destroy(second);
        QVERIFY(!wakes());
        zwlr_output_power_v1_destroy(first);
        QVERIFY(wakes());

        // A command that keeps the output dark counts more than the end of the client.
        zwlr_output_power_v1* const third = turnOff();
        QVERIFY(comp.turnOutputOff(output, /*wakesOnInput=*/false));
        zwlr_output_power_v1_destroy(third);
        QVERIFY(!wakes());
    }

    // A shortcut starts a program that turns the output off and ends, while the user still holds the keys.
    void theReleaseOfTheShortcutLeavesTheOutputDark()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());
        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(
            std::vector<OutputSpec>{{.name = "OUT-1", .width = 400, .height = 300}})));
        const auto cleanup = qScopeGuard([&comp] {
            comp.shutdown();
        });
        const auto isLit = [&comp] {
            return comp.outputs().hot(comp.outputByName("OUT-1"))->powerOn;
        };
        ClientConn client;
        QVERIFY(client.connect(comp.display().socketName()));
        pump(comp, {&client});
        comp.injectKey(1, KEY_LEFTMETA, true);
        comp.injectKey(1, KEY_M, true);
        zwlr_output_power_v1* const power =
            zwlr_output_power_manager_v1_get_output_power(client.wlrOutputPowerMgr, client.outputs.front());
        zwlr_output_power_v1_set_mode(power, ZWLR_OUTPUT_POWER_V1_MODE_OFF);
        zwlr_output_power_v1_destroy(power);
        pump(comp, {&client});
        QVERIFY(!isLit());
        comp.injectKey(1, KEY_M, false);
        comp.injectKey(1, KEY_LEFTMETA, false);
        QVERIFY(!isLit());
        comp.injectKey(1, KEY_M, true);
        QVERIFY(isLit());
        comp.injectKey(1, KEY_M, false);
    }

    // The client ends while the hardware turns the output off for it.
    void aClientThatEndsDuringItsPowerRequestIsSafe()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());
        ClientConn client;
        Compositor comp;
        QVERIFY(comp.init(std::make_unique<PowerBackend>(
            std::vector<OutputSpec>{{.name = "OUT-1", .width = 400, .height = 300}}, [&client] {
                ::shutdown(wl_display_get_fd(client.dpy), SHUT_RDWR);
            })));
        const auto cleanup = qScopeGuard([&comp] {
            comp.shutdown();
        });
        QVERIFY(client.connect(comp.display().socketName()));
        pump(comp, {&client});
        // Both requests arrive together, so an event waits for the client when its connection ends.
        zwlr_output_power_v1* const power =
            zwlr_output_power_manager_v1_get_output_power(client.wlrOutputPowerMgr, client.outputs.front());
        const auto powerGuard = qScopeGuard([power] {
            zwlr_output_power_v1_destroy(power);
        });
        zwlr_output_power_v1_set_mode(power, ZWLR_OUTPUT_POWER_V1_MODE_OFF);
        pump(comp, {&client});
        const OutputHot* const output = comp.outputs().hot(comp.outputByName("OUT-1"));
        QVERIFY(!output->powerOn);
        comp.injectKey(1, KEY_A, true);
        comp.injectKey(1, KEY_A, false);
        QVERIFY(output->powerOn);
    }

    // The hardware does not turn the output on for the client. The next input tries it again.
    void anOutputThatAClientCannotTurnOnWakesOnInput()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());
        auto owned = std::make_unique<PowerBackend>(
            std::vector<OutputSpec>{{.name = "OUT-1", .width = 400, .height = 300}}, [] { });
        PowerBackend* const backend = owned.get();
        Compositor comp;
        QVERIFY(comp.init(std::move(owned)));
        const auto cleanup = qScopeGuard([&comp] {
            comp.shutdown();
        });
        ClientConn client;
        QVERIFY(client.connect(comp.display().socketName()));
        pump(comp, {&client});
        zwlr_output_power_v1* const power =
            zwlr_output_power_manager_v1_get_output_power(client.wlrOutputPowerMgr, client.outputs.front());
        const auto powerGuard = qScopeGuard([power] {
            zwlr_output_power_v1_destroy(power);
        });
        zwlr_output_power_v1_set_mode(power, ZWLR_OUTPUT_POWER_V1_MODE_OFF);
        pump(comp, {&client});
        backend->refusesOn = true;
        zwlr_output_power_v1_set_mode(power, ZWLR_OUTPUT_POWER_V1_MODE_ON);
        pump(comp, {&client});
        const OutputHot* const output = comp.outputs().hot(comp.outputByName("OUT-1"));
        QVERIFY(!output->powerOn);
        backend->refusesOn = false;
        comp.injectKey(1, KEY_A, true);
        comp.injectKey(1, KEY_A, false);
        QVERIFY(output->powerOn);
    }

    // The end of the idle time turns on only what the idle time made dark.
    void theIdleTimeLeavesTheOutputOfAClientDark()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());
        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(
            std::vector<OutputSpec>{{.name = "OUT-1", .width = 400, .height = 300},
                                    {.name = "OUT-2", .width = 400, .height = 300}})));
        const auto cleanup = qScopeGuard([&comp] {
            comp.shutdown();
        });
        const auto litCount = [&comp] {
            return std::ranges::count_if(comp.outputs().ids(), [&comp](OutputId id) {
                return comp.outputs().hot(id)->powerOn;
            });
        };
        ClientConn client;
        QVERIFY(client.connect(comp.display().socketName()));
        pump(comp, {&client});
        zwlr_output_power_v1* const power =
            zwlr_output_power_manager_v1_get_output_power(client.wlrOutputPowerMgr, client.outputs.back());
        const auto powerGuard = qScopeGuard([power] {
            zwlr_output_power_v1_destroy(power);
        });
        zwlr_output_power_v1_set_mode(power, ZWLR_OUTPUT_POWER_V1_MODE_OFF);
        pump(comp, {&client});
        QCOMPARE(litCount(), 1);
        comp.turnOutputsOffByIdle();
        QCOMPARE(litCount(), 0);
        comp.turnOutputsOnAfterIdle();
        QCOMPARE(litCount(), 1);
    }

    void testForeignToplevelIdentifierCorrelationAndFallback()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        std::vector<OutputSpec> specs = {OutputSpec{.name = "OUT-1", .width = 1280, .height = 720, .scale = 1.0}};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-p7b-idcorr"));
        auto cleanupComp = qScopeGuard([&]() {
            comp.shutdown();
        });

        ClientConn app;
        ClientConn observerA;
        ClientConn observerB;
        QVERIFY(app.connect(comp.display().socketName()));
        QVERIFY(observerA.connect(comp.display().socketName()));
        QVERIFY(observerB.connect(comp.display().socketName()));
        pump(comp, {&app, &observerA, &observerB});

        struct HandleRecord
        {
            ext_foreign_toplevel_handle_v1* handle = nullptr;
            std::string identifier;
            std::string title;
            std::string appId;
            int identifierEvents = 0;
            bool closed = false;
        };
        struct ObserverState
        {
            ext_foreign_toplevel_list_v1* list = nullptr;
            std::vector<std::unique_ptr<HandleRecord>> records;
        };

        static const ext_foreign_toplevel_handle_v1_listener kHandleL = {
            .closed =
                [](void* d, ext_foreign_toplevel_handle_v1*) {
                    static_cast<HandleRecord*>(d)->closed = true;
                },
            .done = [](void*, ext_foreign_toplevel_handle_v1*) { },
            .title =
                [](void* d, ext_foreign_toplevel_handle_v1*, const char* t) {
                    static_cast<HandleRecord*>(d)->title = t ? t : "";
                },
            .app_id =
                [](void* d, ext_foreign_toplevel_handle_v1*, const char* a) {
                    static_cast<HandleRecord*>(d)->appId = a ? a : "";
                },
            .identifier =
                [](void* d, ext_foreign_toplevel_handle_v1*, const char* i) {
                    auto* rec = static_cast<HandleRecord*>(d);
                    rec->identifier = i ? i : "";
                    ++rec->identifierEvents;
                },
        };
        static const ext_foreign_toplevel_list_v1_listener kListL = {
            .toplevel =
                [](void* d, ext_foreign_toplevel_list_v1*, ext_foreign_toplevel_handle_v1* h) {
                    auto* st = static_cast<ObserverState*>(d);
                    auto rec = std::make_unique<HandleRecord>();
                    rec->handle = h;
                    HandleRecord* raw = rec.get();
                    st->records.push_back(std::move(rec));
                    ext_foreign_toplevel_handle_v1_add_listener(h, &kHandleL, raw);
                },
            .finished = [](void*, ext_foreign_toplevel_list_v1*) { },
        };

        auto bindExtList = [&](ClientConn& client, ObserverState& st) -> wl_registry* {
            wl_registry* reg = wl_display_get_registry(client.dpy);
            static const wl_registry_listener kRegL = {
                .global =
                    [](void* d, wl_registry* r, std::uint32_t name, const char* iface, std::uint32_t) {
                        if (std::string_view(iface) == ext_foreign_toplevel_list_v1_interface.name) {
                            auto* obs = static_cast<ObserverState*>(d);
                            obs->list = static_cast<ext_foreign_toplevel_list_v1*>(
                                wl_registry_bind(r, name, &ext_foreign_toplevel_list_v1_interface, 1));
                            ext_foreign_toplevel_list_v1_add_listener(obs->list, &kListL, obs);
                        }
                    },
                .global_remove = [](void*, wl_registry*, std::uint32_t) { },
            };
            wl_registry_add_listener(reg, &kRegL, &st);
            return reg;
        };

        ObserverState obsA;
        ObserverState obsB;
        wl_registry* regA = bindExtList(observerA, obsA);
        wl_registry* regB = nullptr;
        auto cleanupObservers = qScopeGuard([&]() {
            for (auto& rec : obsA.records) {
                if (rec && rec->handle) {
                    ext_foreign_toplevel_handle_v1_destroy(rec->handle);
                }
            }
            for (auto& rec : obsB.records) {
                if (rec && rec->handle) {
                    ext_foreign_toplevel_handle_v1_destroy(rec->handle);
                }
            }
            if (obsA.list) {
                ext_foreign_toplevel_list_v1_destroy(obsA.list);
            }
            if (obsB.list) {
                ext_foreign_toplevel_list_v1_destroy(obsB.list);
            }
            if (regA) {
                wl_registry_destroy(regA);
            }
            if (regB) {
                wl_registry_destroy(regB);
            }
        });
        pump(comp, {&app, &observerA, &observerB});
        QVERIFY(obsA.list != nullptr);

        // 1. Wayland toplevel gets its exact stableId ("phosphor-view-N"), immutable across updates.
        ToplevelClient wlWin;
        wlWin.create(app);
        xdg_toplevel_set_title(wlWin.toplevel, "Wayland App");
        xdg_toplevel_set_app_id(wlWin.toplevel, "org.example.wl");
        wl_surface_commit(wlWin.surface);
        pump(comp, {&app, &observerA, &observerB});

        ShmBuf buf;
        QVERIFY(buf.create(app.shm, 320, 240));
        xdg_surface_ack_configure(wlWin.xdgSurf, wlWin.configuredSerial);
        wl_surface_attach(wlWin.surface, buf.buffer, 0, 0);
        wl_surface_commit(wlWin.surface);
        pump(comp, {&app, &observerA, &observerB});

        QCOMPARE(obsA.records.size(), std::size_t{1});
        const ViewId wlView = comp.views().ids().front();
        const std::string wlStableId = comp.views().cold(wlView)->stableId;
        QVERIFY(wlStableId.starts_with("phosphor-view-"));
        QCOMPARE(obsA.records[0]->identifier, wlStableId);
        QCOMPARE(obsA.records[0]->identifierEvents, 1);
        QCOMPARE(comp.foreignToplevelIdForView(wlView), std::string_view(wlStableId));
        QCOMPARE(comp.viewIdFromForeignIdentifier(wlStableId), wlView);

        // Metadata update must not re-emit identifier or change it.
        xdg_toplevel_set_title(wlWin.toplevel, "Wayland App Updated");
        wl_surface_commit(wlWin.surface);
        pump(comp, {&app, &observerA, &observerB});
        QCOMPARE(obsA.records[0]->title, std::string("Wayland App Updated"));
        QCOMPARE(obsA.records[0]->identifier, wlStableId);
        QCOMPARE(obsA.records[0]->identifierEvents, 1);

        // 2. XWayland view gets its exact stableId ("x11-N"), and remapping rotates both stableId and identifier.
        const ViewId x11View =
            comp.createXwaylandView(SurfaceId{}, RectI{40, 40, 300, 200}, "X11 App", "x11.app", ViewSizeHints{});
        QVERIFY(x11View.isValid());
        const std::string x11InitialStable = comp.views().cold(x11View)->stableId;
        QVERIFY(x11InitialStable.starts_with("x11-"));
        comp.setXwaylandViewMapped(x11View, true);
        pump(comp, {&app, &observerA, &observerB});

        QCOMPARE(obsA.records.size(), std::size_t{2});
        QCOMPARE(obsA.records[1]->identifier, x11InitialStable);
        QCOMPARE(comp.foreignToplevelIdForView(x11View), std::string_view(x11InitialStable));
        QCOMPARE(comp.viewIdFromForeignIdentifier(x11InitialStable), x11View);

        // Late-binding observerB receives the exact same identifiers for both mapped views.
        regB = bindExtList(observerB, obsB);
        pump(comp, {&app, &observerA, &observerB});
        QCOMPARE(obsB.records.size(), std::size_t{2});
        std::vector<std::string> obsBIds = {obsB.records[0]->identifier, obsB.records[1]->identifier};
        QVERIFY(std::find(obsBIds.begin(), obsBIds.end(), wlStableId) != obsBIds.end());
        QVERIFY(std::find(obsBIds.begin(), obsBIds.end(), x11InitialStable) != obsBIds.end());

        // Unmap and remap XWayland view -> rotated stableId and distinct identifier.
        comp.setXwaylandViewMapped(x11View, false);
        pump(comp, {&app, &observerA, &observerB});
        QVERIFY(obsA.records[1]->closed);
        QVERIFY(comp.foreignToplevelIdForView(x11View).empty());
        QVERIFY(!comp.viewIdFromForeignIdentifier(x11InitialStable).isValid());

        comp.setXwaylandViewMapped(x11View, true);
        pump(comp, {&app, &observerA, &observerB});
        QCOMPARE(obsA.records.size(), std::size_t{3});
        const std::string x11RemappedStable = comp.views().cold(x11View)->stableId;
        QVERIFY(x11RemappedStable != x11InitialStable);
        QVERIFY(x11RemappedStable.starts_with("x11-"));
        QCOMPARE(obsA.records[2]->identifier, x11RemappedStable);
        QCOMPARE(comp.foreignToplevelIdForView(x11View), std::string_view(x11RemappedStable));
        QCOMPARE(comp.viewIdFromForeignIdentifier(x11RemappedStable), x11View);
        QVERIFY(!comp.viewIdFromForeignIdentifier(x11InitialStable).isValid());

        // 3. Fallback when stableId violates protocol constraints (> 32 bytes, non-ASCII/control, or colliding).
        const ViewId badView =
            comp.createXwaylandView(SurfaceId{}, RectI{80, 80, 200, 150}, "Bad ID", "bad.id", ViewSizeHints{});
        QVERIFY(badView.isValid());
        comp.views().cold(badView)->stableId = std::string(40, 'a'); // Exceeds 32-byte protocol limit.
        comp.setXwaylandViewMapped(badView, true);
        pump(comp, {&app, &observerA, &observerB});
        QCOMPARE(obsA.records.size(), std::size_t{4});
        const std::string fallbackLong = obsA.records[3]->identifier;
        QVERIFY(!fallbackLong.empty());
        QVERIFY(fallbackLong.size() <= ForeignToplevelGlobal::kMaxProtocolIdentifierBytes);
        QVERIFY(fallbackLong.starts_with("phosphor-"));
        QCOMPARE(comp.foreignToplevelIdForView(badView), std::string_view(fallbackLong));
        QCOMPARE(comp.viewIdFromForeignIdentifier(fallbackLong), badView);

        // Non-ASCII and control-byte stableIds also fall back cleanly.
        const ViewId nonAsciiView =
            comp.createXwaylandView(SurfaceId{}, RectI{90, 90, 200, 150}, "NonAscii", "nonascii.id", ViewSizeHints{});
        QVERIFY(nonAsciiView.isValid());
        comp.views().cold(nonAsciiView)->stableId = "bad-\xC3\xA9";
        comp.setXwaylandViewMapped(nonAsciiView, true);
        pump(comp, {&app, &observerA, &observerB});
        QCOMPARE(obsA.records.size(), std::size_t{5});
        const std::string fallbackNonAscii = obsA.records[4]->identifier;
        QVERIFY(!fallbackNonAscii.empty());
        QVERIFY(fallbackNonAscii.starts_with("phosphor-"));
        QCOMPARE(comp.foreignToplevelIdForView(nonAsciiView), std::string_view(fallbackNonAscii));
        QCOMPARE(comp.viewIdFromForeignIdentifier(fallbackNonAscii), nonAsciiView);

        const ViewId ctrlByteView =
            comp.createXwaylandView(SurfaceId{}, RectI{100, 100, 200, 150}, "CtrlByte", "ctrl.id", ViewSizeHints{});
        QVERIFY(ctrlByteView.isValid());
        comp.views().cold(ctrlByteView)->stableId = std::string("bad\x01id", 6);
        comp.setXwaylandViewMapped(ctrlByteView, true);
        pump(comp, {&app, &observerA, &observerB});
        QCOMPARE(obsA.records.size(), std::size_t{6});
        const std::string fallbackCtrl = obsA.records[5]->identifier;
        QVERIFY(!fallbackCtrl.empty());
        QVERIFY(fallbackCtrl.starts_with("phosphor-"));
        QCOMPARE(comp.foreignToplevelIdForView(ctrlByteView), std::string_view(fallbackCtrl));
        QCOMPARE(comp.viewIdFromForeignIdentifier(fallbackCtrl), ctrlByteView);

        // Colliding stableId with an already-active view also falls back cleanly to a unique identifier.
        const ViewId collideView =
            comp.createXwaylandView(SurfaceId{}, RectI{120, 120, 200, 150}, "Collide", "collide.id", ViewSizeHints{});
        QVERIFY(collideView.isValid());
        comp.views().cold(collideView)->stableId = wlStableId;
        comp.setXwaylandViewMapped(collideView, true);
        pump(comp, {&app, &observerA, &observerB});
        QCOMPARE(obsA.records.size(), std::size_t{7});
        const std::string fallbackCollide = obsA.records[6]->identifier;
        QVERIFY(!fallbackCollide.empty());
        QVERIFY(fallbackCollide != wlStableId);
        QVERIFY(fallbackCollide != fallbackLong);
        QVERIFY(fallbackCollide != fallbackNonAscii);
        QVERIFY(fallbackCollide != fallbackCtrl);
        QVERIFY(fallbackCollide.starts_with("phosphor-"));
        QCOMPARE(comp.foreignToplevelIdForView(collideView), std::string_view(fallbackCollide));
        QCOMPARE(comp.viewIdFromForeignIdentifier(fallbackCollide), collideView);
        QCOMPARE(comp.viewIdFromForeignIdentifier(wlStableId), wlView);

        // 4. Unrotated custom stableId across 2+ remaps never reuses the retired stableId.
        const ViewId repeatView =
            comp.createXwaylandView(SurfaceId{}, RectI{140, 140, 200, 150}, "Repeat", "repeat.id", ViewSizeHints{});
        QVERIFY(repeatView.isValid());
        comp.views().cold(repeatView)->stableId = "custom-repeat-id";
        comp.setXwaylandViewMapped(repeatView, true);
        pump(comp, {&app, &observerA, &observerB});
        QCOMPARE(comp.foreignToplevelIdForView(repeatView), std::string_view("custom-repeat-id"));

        comp.foreignToplevel().onViewClosed(repeatView);
        comp.foreignToplevel().onViewMapped(repeatView);
        const std::string repeatMap2(comp.foreignToplevelIdForView(repeatView));
        QVERIFY(repeatMap2 != "custom-repeat-id");
        QVERIFY(repeatMap2.starts_with("phosphor-"));

        comp.foreignToplevel().onViewClosed(repeatView);
        comp.foreignToplevel().onViewMapped(repeatView);
        const std::string repeatMap3(comp.foreignToplevelIdForView(repeatView));
        QVERIFY(repeatMap3 != "custom-repeat-id");
        QVERIFY(repeatMap3 != repeatMap2);
        QVERIFY(repeatMap3.starts_with("phosphor-"));

        // 5. Detached ext_foreign_toplevel_handle_v1 (parent ext_foreign_toplevel_list_v1 destroyed) still
        //    receives closed and stops resolving when the view unmaps/destroys.
        HandleRecord* detachedRec = nullptr;
        for (auto& rec : obsB.records) {
            if (rec && rec->identifier == wlStableId) {
                detachedRec = rec.get();
                break;
            }
        }
        QVERIFY(detachedRec != nullptr);
        QVERIFY(!detachedRec->closed);
        ext_foreign_toplevel_list_v1_destroy(obsB.list);
        obsB.list = nullptr;
        pump(comp, {&app, &observerA, &observerB});
        QVERIFY(!detachedRec->closed);

        // Locate the server-side wl_resource for the detached handle and verify it resolves while mapped.
        wl_resource* detachedServerRes = nullptr;
        const std::uint32_t detachedObjId = wl_proxy_get_id(reinterpret_cast<wl_proxy*>(detachedRec->handle));
        wl_list* clientList = wl_display_get_client_list(comp.display().wlDisplay());
        wl_client* clientIter = nullptr;
        wl_client_for_each(clientIter, clientList)
        {
            if (wl_resource* const candidate = wl_client_get_object(clientIter, detachedObjId)) {
                if (comp.foreignToplevel().viewIdFromExtHandle(candidate) == wlView) {
                    detachedServerRes = candidate;
                    break;
                }
            }
        }
        QVERIFY(detachedServerRes != nullptr);
        QCOMPARE(comp.foreignToplevel().viewIdFromExtHandle(detachedServerRes), wlView);

        // Unmap the Wayland view -> detached handle must receive closed and stop resolving in viewIdFromExtHandle.
        wl_surface_attach(wlWin.surface, nullptr, 0, 0);
        wl_surface_commit(wlWin.surface);
        pump(comp, {&app, &observerA, &observerB});
        QVERIFY(detachedRec->closed);
        QVERIFY(!comp.foreignToplevel().viewIdFromExtHandle(detachedServerRes).isValid());
        QVERIFY(comp.foreignToplevelIdForView(wlView).empty());
        QVERIFY(!comp.viewIdFromForeignIdentifier(wlStableId).isValid());

        comp.destroyXwaylandView(repeatView);
        comp.destroyXwaylandView(collideView);
        comp.destroyXwaylandView(ctrlByteView);
        comp.destroyXwaylandView(nonAsciiView);
        comp.destroyXwaylandView(badView);
        comp.destroyXwaylandView(x11View);
        pump(comp, {&app, &observerA, &observerB});
    }
};

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("phosphor"));
    QGuiApplication app(argc, argv);
    TestPhase7bShell tc;
    return QTest::qExec(&tc, argc, argv);
}

#include "test_phase7b_shell.moc"
