// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <core/Compositor.h>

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
#include "ext-session-lock-v1-client-protocol.h"
#include "text-input-unstable-v3-client-protocol.h"
#include "wlr-foreign-toplevel-management-unstable-v1-client-protocol.h"
#include "xdg-activation-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"

#include <QScopeGuard>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QTest>

#include <linux/input-event-codes.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>
#include <wayland-client.h>

#include <algorithm>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

using namespace Phosphor;

namespace {

constexpr std::uint64_t Second = 1'000'000'000ULL;

/// A headless backend that has another name, so that a lock waits for a frame that never comes.
class PresentingMockBackend final : public IBackend
{
public:
    explicit PresentingMockBackend(std::vector<OutputSpec> specs)
        : m_inner(std::move(specs))
    {
    }

    std::string_view name() const noexcept override
    {
        return "mock-drm";
    }

    bool start(Compositor& compositor) override
    {
        return m_inner.start(compositor);
    }

    void stop(Compositor& compositor) override
    {
        m_inner.stop(compositor);
    }

private:
    HeadlessBackend m_inner;
};

/// A Wayland client that writes down each input event that it gets, with the name of the surface.
class Client
{
public:
    Client() = default;
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    ~Client()
    {
        disconnect();
    }

    bool connect(Compositor& comp)
    {
        display = wl_display_connect(comp.display().socketName().c_str());
        if (!display) {
            return false;
        }
        registry = wl_display_get_registry(display);
        static const wl_registry_listener kListener = {
            .global =
                [](void* data, wl_registry* reg, std::uint32_t name, const char* iface, std::uint32_t version) {
                    static_cast<Client*>(data)->bind(reg, name, iface, version);
                },
            .global_remove = [](void*, wl_registry*, std::uint32_t) { },
        };
        wl_registry_add_listener(registry, &kListener, this);
        pump(comp);
        if (!seat || !layerShell || !dataManager || !textInputManager) {
            return false;
        }
        watchClipboardAndTextInput();
        pump(comp);
        return compositor && shm && seat && keyboard && pointer && wmBase && activation && lockManager;
    }

    void pump(Compositor& comp)
    {
        for (int i = 0; i < 4 && display; ++i) {
            wl_display_flush(display);
            comp.display().dispatchPending(0);
            comp.display().flushClients();
            wl_display_dispatch_pending(display);
            if (wl_display_prepare_read(display) == 0) {
                pollfd pfd{.fd = wl_display_get_fd(display), .events = POLLIN, .revents = 0};
                // The compositor runs in this thread and has flushed already, so a wait gets nothing more.
                if (::poll(&pfd, 1, 0) > 0) {
                    wl_display_read_events(display);
                } else {
                    wl_display_cancel_read(display);
                }
                wl_display_dispatch_pending(display);
            }
        }
    }

    /// Copy a text. The last click of the client allows it.
    void copyText(Compositor& comp)
    {
        m_source = wl_data_device_manager_create_data_source(dataManager);
        static const wl_data_source_listener kSource = []() {
            wl_data_source_listener l{};
            l.target = [](void*, wl_data_source*, const char*) { };
            l.send = [](void*, wl_data_source*, const char*, std::int32_t fd) {
                ::close(fd);
            };
            l.cancelled = [](void*, wl_data_source*) { };
            return l;
        }();
        wl_data_source_add_listener(m_source, &kSource, nullptr);
        wl_data_source_offer(m_source, "text/plain");
        wl_data_device_set_selection(dataDevice, m_source, lastButtonSerial);
        pump(comp);
    }

    /// End the connection with no request, as a crash does.
    void crash(Compositor& comp)
    {
        ::shutdown(wl_display_get_fd(display), SHUT_RDWR);
        disconnect();
        for (int i = 0; i < 4; ++i) {
            comp.display().dispatchPending(0);
        }
    }

    wl_buffer* createBuffer(std::int32_t width, std::int32_t height)
    {
        const std::size_t size = static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4U;
        const int fd = ::memfd_create("phosphor-focus-lock", MFD_CLOEXEC);
        if (fd < 0) {
            return nullptr;
        }
        if (::ftruncate(fd, static_cast<off_t>(size)) != 0) {
            ::close(fd);
            return nullptr;
        }
        wl_shm_pool* const pool = wl_shm_create_pool(shm, fd, static_cast<std::int32_t>(size));
        ::close(fd);
        wl_buffer* const buffer = wl_shm_pool_create_buffer(pool, 0, width, height, width * 4, WL_SHM_FORMAT_ARGB8888);
        wl_shm_pool_destroy(pool);
        return buffer;
    }

    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_compositor* compositor = nullptr;
    wl_shm* shm = nullptr;
    wl_seat* seat = nullptr;
    wl_keyboard* keyboard = nullptr;
    wl_pointer* pointer = nullptr;
    xdg_wm_base* wmBase = nullptr;
    xdg_activation_v1* activation = nullptr;
    ext_session_lock_manager_v1* lockManager = nullptr;
    zwlr_layer_shell_v1* layerShell = nullptr;
    wl_data_device_manager* dataManager = nullptr;
    wl_data_device* dataDevice = nullptr;
    zwp_text_input_manager_v3* textInputManager = nullptr;
    zwp_text_input_v3* textInput = nullptr;
    std::vector<wl_output*> outputs;
    std::uint32_t lastButtonSerial = 0;
    /// The input events, such as "keyboard enter A".
    QStringList events;
    /// The layout group of the last modifiers event.
    std::uint32_t group = 0;

private:
    static QString nameOf(wl_surface* surface)
    {
        const auto* const name = surface ? static_cast<const std::string*>(wl_surface_get_user_data(surface)) : nullptr;
        return name ? QString::fromStdString(*name) : QStringLiteral("?");
    }

    void watchClipboardAndTextInput()
    {
        dataDevice = wl_data_device_manager_get_data_device(dataManager, seat);
        static const wl_data_device_listener kDevice = {
            .data_offer =
                [](void* d, wl_data_device*, wl_data_offer* offer) {
                    static const wl_data_offer_listener kOffer = []() {
                        wl_data_offer_listener l{};
                        l.offer = [](void*, wl_data_offer*, const char*) { };
                        return l;
                    }();
                    wl_data_offer_add_listener(offer, &kOffer, nullptr);
                    static_cast<Client*>(d)->m_offers.push_back(offer);
                    static_cast<Client*>(d)->add(QStringLiteral("clipboard offer"));
                },
            .enter = [](void*, wl_data_device*, std::uint32_t, wl_surface*, wl_fixed_t, wl_fixed_t, wl_data_offer*) { },
            .leave = [](void*, wl_data_device*) { },
            .motion = [](void*, wl_data_device*, std::uint32_t, wl_fixed_t, wl_fixed_t) { },
            .drop = [](void*, wl_data_device*) { },
            .selection = [](void*, wl_data_device*, wl_data_offer*) { },
        };
        wl_data_device_add_listener(dataDevice, &kDevice, this);
        textInput = zwp_text_input_manager_v3_get_text_input(textInputManager, seat);
        static const zwp_text_input_v3_listener kText = []() {
            zwp_text_input_v3_listener l{};
            l.enter = [](void* d, zwp_text_input_v3*, wl_surface* s) {
                static_cast<Client*>(d)->add(QStringLiteral("text input enter ") + nameOf(s));
            };
            l.leave = [](void* d, zwp_text_input_v3*, wl_surface* s) {
                static_cast<Client*>(d)->add(QStringLiteral("text input leave ") + nameOf(s));
            };
            l.preedit_string = [](void*, zwp_text_input_v3*, const char*, std::int32_t, std::int32_t) { };
            l.commit_string = [](void*, zwp_text_input_v3*, const char*) { };
            l.delete_surrounding_text = [](void*, zwp_text_input_v3*, std::uint32_t, std::uint32_t) { };
            l.done = [](void*, zwp_text_input_v3*, std::uint32_t) { };
            return l;
        }();
        zwp_text_input_v3_add_listener(textInput, &kText, this);
    }

    void add(const QString& event)
    {
        events.append(event);
    }

    void bind(wl_registry* reg, std::uint32_t name, std::string_view iface, std::uint32_t version)
    {
        if (iface == wl_compositor_interface.name) {
            compositor = static_cast<wl_compositor*>(wl_registry_bind(reg, name, &wl_compositor_interface, 4));
        } else if (iface == wl_shm_interface.name) {
            shm = static_cast<wl_shm*>(wl_registry_bind(reg, name, &wl_shm_interface, 1));
        } else if (iface == wl_output_interface.name) {
            outputs.push_back(static_cast<wl_output*>(wl_registry_bind(reg, name, &wl_output_interface, 1)));
        } else if (iface == xdg_wm_base_interface.name) {
            wmBase = static_cast<xdg_wm_base*>(wl_registry_bind(reg, name, &xdg_wm_base_interface, 1));
        } else if (iface == xdg_activation_v1_interface.name) {
            activation = static_cast<xdg_activation_v1*>(wl_registry_bind(reg, name, &xdg_activation_v1_interface, 1));
        } else if (iface == ext_session_lock_manager_v1_interface.name) {
            lockManager = static_cast<ext_session_lock_manager_v1*>(
                wl_registry_bind(reg, name, &ext_session_lock_manager_v1_interface, 1));
        } else if (iface == zwlr_layer_shell_v1_interface.name) {
            layerShell =
                static_cast<zwlr_layer_shell_v1*>(wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface, 1));
        } else if (iface == wl_data_device_manager_interface.name) {
            dataManager =
                static_cast<wl_data_device_manager*>(wl_registry_bind(reg, name, &wl_data_device_manager_interface, 1));
        } else if (iface == zwp_text_input_manager_v3_interface.name) {
            textInputManager = static_cast<zwp_text_input_manager_v3*>(
                wl_registry_bind(reg, name, &zwp_text_input_manager_v3_interface, 1));
        } else if (iface == wl_seat_interface.name) {
            seat = static_cast<wl_seat*>(
                wl_registry_bind(reg, name, &wl_seat_interface, std::min<std::uint32_t>(version, 5)));
            keyboard = wl_seat_get_keyboard(seat);
            static const wl_keyboard_listener kKeyboard = {
                .keymap =
                    [](void*, wl_keyboard*, std::uint32_t, std::int32_t fd, std::uint32_t) {
                        ::close(fd);
                    },
                .enter =
                    [](void* d, wl_keyboard*, std::uint32_t, wl_surface* s, wl_array*) {
                        static_cast<Client*>(d)->add(QStringLiteral("keyboard enter ") + nameOf(s));
                    },
                .leave =
                    [](void* d, wl_keyboard*, std::uint32_t, wl_surface* s) {
                        static_cast<Client*>(d)->add(QStringLiteral("keyboard leave ") + nameOf(s));
                    },
                .key =
                    [](void* d, wl_keyboard*, std::uint32_t, std::uint32_t, std::uint32_t key, std::uint32_t state) {
                        static_cast<Client*>(d)->add(QStringLiteral("key %1 %2").arg(key).arg(state));
                    },
                .modifiers =
                    [](void* d, wl_keyboard*, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t,
                       std::uint32_t newGroup) {
                        static_cast<Client*>(d)->group = newGroup;
                        static_cast<Client*>(d)->add(QStringLiteral("modifiers"));
                    },
                .repeat_info = [](void*, wl_keyboard*, std::int32_t, std::int32_t) { },
            };
            wl_keyboard_add_listener(keyboard, &kKeyboard, this);
            pointer = wl_seat_get_pointer(seat);
            static const wl_pointer_listener kPointer = []() {
                wl_pointer_listener l{};
                l.enter = [](void* d, wl_pointer*, std::uint32_t, wl_surface* s, wl_fixed_t, wl_fixed_t) {
                    static_cast<Client*>(d)->add(QStringLiteral("pointer enter ") + nameOf(s));
                };
                l.leave = [](void* d, wl_pointer*, std::uint32_t, wl_surface* s) {
                    static_cast<Client*>(d)->add(QStringLiteral("pointer leave ") + nameOf(s));
                };
                l.motion = [](void* d, wl_pointer*, std::uint32_t, wl_fixed_t, wl_fixed_t) {
                    static_cast<Client*>(d)->add(QStringLiteral("motion"));
                };
                l.button = [](void* d, wl_pointer*, std::uint32_t serial, std::uint32_t, std::uint32_t, std::uint32_t) {
                    static_cast<Client*>(d)->lastButtonSerial = serial;
                    static_cast<Client*>(d)->add(QStringLiteral("button"));
                };
                l.axis = [](void* d, wl_pointer*, std::uint32_t, std::uint32_t, wl_fixed_t) {
                    static_cast<Client*>(d)->add(QStringLiteral("axis"));
                };
                l.frame = [](void*, wl_pointer*) { };
                l.axis_source = [](void*, wl_pointer*, std::uint32_t) { };
                l.axis_stop = [](void*, wl_pointer*, std::uint32_t, std::uint32_t) { };
                l.axis_discrete = [](void*, wl_pointer*, std::uint32_t, std::int32_t) { };
                return l;
            }();
            wl_pointer_add_listener(pointer, &kPointer, this);
        }
    }

    void disconnect()
    {
        if (!display) {
            return;
        }
        for (wl_output* const output : outputs) {
            wl_output_destroy(output);
        }
        outputs.clear();
        const auto drop = [](auto*& proxy, auto destroy) {
            if (proxy) {
                destroy(proxy);
                proxy = nullptr;
            }
        };
        for (wl_data_offer* const offer : m_offers) {
            wl_data_offer_destroy(offer);
        }
        m_offers.clear();
        drop(m_source, wl_data_source_destroy);
        drop(dataDevice, wl_data_device_destroy);
        drop(dataManager, wl_data_device_manager_destroy);
        drop(textInput, zwp_text_input_v3_destroy);
        drop(textInputManager, zwp_text_input_manager_v3_destroy);
        drop(layerShell, zwlr_layer_shell_v1_destroy);
        drop(lockManager, ext_session_lock_manager_v1_destroy);
        drop(activation, xdg_activation_v1_destroy);
        drop(wmBase, xdg_wm_base_destroy);
        drop(pointer, wl_pointer_destroy);
        drop(keyboard, wl_keyboard_destroy);
        drop(seat, wl_seat_destroy);
        drop(shm, wl_shm_destroy);
        drop(compositor, wl_compositor_destroy);
        drop(registry, wl_registry_destroy);
        wl_display_disconnect(display);
        display = nullptr;
    }

    std::vector<wl_data_offer*> m_offers;
    wl_data_source* m_source = nullptr;
};

/// An application window. It draws what each configure asks for.
class Window
{
public:
    Window(Client& client, std::string windowName)
        : m_client(client)
        , m_name(std::move(windowName))
    {
        surface = wl_compositor_create_surface(client.compositor);
        wl_surface_set_user_data(surface, &m_name);
        m_xdgSurface = xdg_wm_base_get_xdg_surface(client.wmBase, surface);
        static const xdg_surface_listener kSurface = {
            .configure =
                [](void* d, xdg_surface* xs, std::uint32_t serial) {
                    auto* const self = static_cast<Window*>(d);
                    self->states.append(self->activated ? QStringLiteral("active") : QStringLiteral("inactive"));
                    xdg_surface_ack_configure(xs, serial);
                },
        };
        xdg_surface_add_listener(m_xdgSurface, &kSurface, this);
        m_toplevel = xdg_surface_get_toplevel(m_xdgSurface);
        static const xdg_toplevel_listener kToplevel = []() {
            xdg_toplevel_listener l{};
            l.configure = [](void* d, xdg_toplevel*, std::int32_t, std::int32_t, wl_array* list) {
                auto* const self = static_cast<Window*>(d);
                const auto* const first = static_cast<const std::uint32_t*>(list->data);
                self->activated = std::find(first, first + list->size / sizeof(std::uint32_t),
                                            static_cast<std::uint32_t>(XDG_TOPLEVEL_STATE_ACTIVATED))
                    != first + list->size / sizeof(std::uint32_t);
            };
            l.close = [](void*, xdg_toplevel*) { };
            return l;
        }();
        xdg_toplevel_add_listener(m_toplevel, &kToplevel, this);
        xdg_toplevel_set_app_id(m_toplevel, m_name.c_str());
        wl_surface_commit(surface);
    }

    Window(const Window&) = delete;
    Window& operator=(const Window&) = delete;

    ~Window()
    {
        close();
    }

    void show(std::int32_t width = 300, std::int32_t height = 200)
    {
        if (m_buffer) {
            wl_buffer_destroy(m_buffer);
        }
        m_buffer = m_client.createBuffer(width, height);
        wl_surface_attach(surface, m_buffer, 0, 0);
        wl_surface_commit(surface);
    }

    void hide()
    {
        wl_surface_attach(surface, nullptr, 0, 0);
        wl_surface_commit(surface);
        wl_buffer_destroy(m_buffer);
        m_buffer = nullptr;
    }

    void close()
    {
        if (!surface) {
            return;
        }
        xdg_toplevel_destroy(m_toplevel);
        xdg_surface_destroy(m_xdgSurface);
        wl_surface_destroy(surface);
        surface = nullptr;
        if (m_buffer) {
            wl_buffer_destroy(m_buffer);
            m_buffer = nullptr;
        }
    }

    /// Ask for the focus with a token. @p source gives the click and the window that ask for it.
    void askForFocus(Compositor& comp, Window* source = nullptr)
    {
        Client& asks = source ? source->m_client : m_client;
        std::string token;
        xdg_activation_token_v1* const request = xdg_activation_v1_get_activation_token(asks.activation);
        static const xdg_activation_token_v1_listener kListener = {
            .done =
                [](void* d, xdg_activation_token_v1*, const char* value) {
                    *static_cast<std::string*>(d) = value;
                },
        };
        xdg_activation_token_v1_add_listener(request, &kListener, &token);
        if (source) {
            xdg_activation_token_v1_set_serial(request, asks.lastButtonSerial, asks.seat);
            xdg_activation_token_v1_set_surface(request, source->surface);
        }
        xdg_activation_token_v1_commit(request);
        asks.pump(comp);
        xdg_activation_v1_activate(m_client.activation, token.c_str(), surface);
        xdg_activation_token_v1_destroy(request);
        asks.pump(comp);
        m_client.pump(comp);
    }

    wl_surface* surface = nullptr;
    bool activated = false;
    /// "active" or "inactive" for each configure.
    QStringList states;

private:
    Client& m_client;
    std::string m_name;
    xdg_surface* m_xdgSurface = nullptr;
    xdg_toplevel* m_toplevel = nullptr;
    wl_buffer* m_buffer = nullptr;
};

/// A bar at the top edge, on the top layer, that takes no keyboard.
class Panel
{
public:
    explicit Panel(Client& client)
        : m_client(client)
        , m_surface(wl_compositor_create_surface(client.compositor))
        , m_layer(zwlr_layer_shell_v1_get_layer_surface(client.layerShell, m_surface, nullptr,
                                                        ZWLR_LAYER_SHELL_V1_LAYER_TOP, "panel"))
    {
        wl_surface_set_user_data(m_surface, &m_name);
        static const zwlr_layer_surface_v1_listener kListener = {
            .configure =
                [](void* d, zwlr_layer_surface_v1* layer, std::uint32_t serial, std::uint32_t, std::uint32_t) {
                    auto* const self = static_cast<Panel*>(d);
                    zwlr_layer_surface_v1_ack_configure(layer, serial);
                    if (!self->m_buffer) {
                        self->m_buffer = self->m_client.createBuffer(1280, 40);
                    }
                    wl_surface_attach(self->m_surface, self->m_buffer, 0, 0);
                    wl_surface_commit(self->m_surface);
                },
            .closed = [](void*, zwlr_layer_surface_v1*) { },
        };
        zwlr_layer_surface_v1_add_listener(m_layer, &kListener, this);
        zwlr_layer_surface_v1_set_anchor(m_layer, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP);
        zwlr_layer_surface_v1_set_size(m_layer, 1280, 40);
        wl_surface_commit(m_surface);
    }

    Panel(const Panel&) = delete;
    Panel& operator=(const Panel&) = delete;

    ~Panel()
    {
        zwlr_layer_surface_v1_destroy(m_layer);
        wl_surface_destroy(m_surface);
        if (m_buffer) {
            wl_buffer_destroy(m_buffer);
        }
    }

private:
    Client& m_client;
    std::string m_name = "panel";
    wl_surface* m_surface = nullptr;
    zwlr_layer_surface_v1* m_layer = nullptr;
    wl_buffer* m_buffer = nullptr;
};

/// A lock screen with a surface on each output.
class LockScreen
{
public:
    LockScreen() = default;
    LockScreen(const LockScreen&) = delete;
    LockScreen& operator=(const LockScreen&) = delete;

    ~LockScreen()
    {
        dropProxies();
    }

    bool lock(Compositor& comp)
    {
        if (!client.connect(comp)) {
            return false;
        }
        m_lock = ext_session_lock_manager_v1_lock(client.lockManager);
        static const ext_session_lock_v1_listener kLock = {
            .locked =
                [](void* d, ext_session_lock_v1*) {
                    static_cast<LockScreen*>(d)->confirmed = true;
                },
            .finished = [](void*, ext_session_lock_v1*) { },
        };
        ext_session_lock_v1_add_listener(m_lock, &kLock, this);
        for (wl_output* const output : client.outputs) {
            auto pane = std::make_unique<Pane>();
            pane->client = &client;
            pane->name = "lock" + std::to_string(m_panes.size() + 1);
            pane->surface = wl_compositor_create_surface(client.compositor);
            wl_surface_set_user_data(pane->surface, &pane->name);
            pane->lockSurface = ext_session_lock_v1_get_lock_surface(m_lock, pane->surface, output);
            static const ext_session_lock_surface_v1_listener kSurface = {
                .configure =
                    [](void* d, ext_session_lock_surface_v1* ls, std::uint32_t serial, std::uint32_t w,
                       std::uint32_t h) {
                        auto* const self = static_cast<Pane*>(d);
                        ext_session_lock_surface_v1_ack_configure(ls, serial);
                        if (!self->buffer) {
                            self->buffer =
                                self->client->createBuffer(static_cast<std::int32_t>(w), static_cast<std::int32_t>(h));
                        }
                        wl_surface_attach(self->surface, self->buffer, 0, 0);
                        wl_surface_commit(self->surface);
                    },
            };
            ext_session_lock_surface_v1_add_listener(pane->lockSurface, &kSurface, pane.get());
            m_panes.push_back(std::move(pane));
        }
        client.pump(comp);
        client.pump(comp);
        return comp.isSessionLocked();
    }

    /// Draw each surface again, as a lock screen does for each typed character.
    void redraw(Compositor& comp)
    {
        for (const std::unique_ptr<Pane>& pane : m_panes) {
            wl_surface_attach(pane->surface, pane->buffer, 0, 0);
            wl_surface_commit(pane->surface);
        }
        client.pump(comp);
    }

    void unlock(Compositor& comp)
    {
        ext_session_lock_v1_unlock_and_destroy(m_lock);
        m_lock = nullptr;
        client.pump(comp);
    }

    void crash(Compositor& comp)
    {
        ::shutdown(wl_display_get_fd(client.display), SHUT_RDWR);
        dropProxies();
        client.crash(comp);
    }

    Client client;
    bool confirmed = false;

private:
    struct Pane
    {
        Client* client = nullptr;
        std::string name;
        wl_surface* surface = nullptr;
        ext_session_lock_surface_v1* lockSurface = nullptr;
        wl_buffer* buffer = nullptr;
    };

    void dropProxies()
    {
        for (const std::unique_ptr<Pane>& pane : m_panes) {
            ext_session_lock_surface_v1_destroy(pane->lockSurface);
            wl_surface_destroy(pane->surface);
            if (pane->buffer) {
                wl_buffer_destroy(pane->buffer);
            }
        }
        m_panes.clear();
        if (m_lock) {
            ext_session_lock_v1_destroy(m_lock);
            m_lock = nullptr;
        }
    }

    ext_session_lock_v1* m_lock = nullptr;
    std::vector<std::unique_ptr<Pane>> m_panes;
};

/// A client that activates windows through wlr-foreign-toplevel-management, as a taskbar does.
class Taskbar
{
public:
    Taskbar() = default;
    Taskbar(const Taskbar&) = delete;
    Taskbar& operator=(const Taskbar&) = delete;

    ~Taskbar()
    {
        for (const auto& [handle, appId] : m_appIds) {
            zwlr_foreign_toplevel_handle_v1_destroy(handle);
        }
        if (m_manager) {
            zwlr_foreign_toplevel_manager_v1_destroy(m_manager);
        }
        if (m_registry) {
            wl_registry_destroy(m_registry);
        }
    }

    bool activate(Compositor& comp, const std::string& appId)
    {
        if (!m_client.connect(comp)) {
            return false;
        }
        m_registry = wl_display_get_registry(m_client.display);
        static const wl_registry_listener kRegistry = {
            .global =
                [](void* d, wl_registry* reg, std::uint32_t name, const char* iface, std::uint32_t) {
                    if (std::string_view(iface) == zwlr_foreign_toplevel_manager_v1_interface.name) {
                        addManager(d, reg, name);
                    }
                },
            .global_remove = [](void*, wl_registry*, std::uint32_t) { },
        };
        wl_registry_add_listener(m_registry, &kRegistry, this);
        m_client.pump(comp);
        for (const auto& [handle, handleAppId] : m_appIds) {
            if (handleAppId == appId) {
                zwlr_foreign_toplevel_handle_v1_activate(handle, m_client.seat);
                m_client.pump(comp);
                return true;
            }
        }
        return false;
    }

private:
    Client m_client;
    wl_registry* m_registry = nullptr;
    zwlr_foreign_toplevel_manager_v1* m_manager = nullptr;
    std::map<zwlr_foreign_toplevel_handle_v1*, std::string> m_appIds;

    static void addManager(void* d, wl_registry* reg, std::uint32_t name)
    {
        auto* const self = static_cast<Taskbar*>(d);
        self->m_manager = static_cast<zwlr_foreign_toplevel_manager_v1*>(
            wl_registry_bind(reg, name, &zwlr_foreign_toplevel_manager_v1_interface, 1));
        static const zwlr_foreign_toplevel_manager_v1_listener kManager = {
            .toplevel = &addWindow,
            .finished = [](void*, zwlr_foreign_toplevel_manager_v1*) { },
        };
        zwlr_foreign_toplevel_manager_v1_add_listener(self->m_manager, &kManager, self);
    }

    static void addWindow(void* d, zwlr_foreign_toplevel_manager_v1*, zwlr_foreign_toplevel_handle_v1* handle)
    {
        static_cast<Taskbar*>(d)->m_appIds[handle] = {};
        static const zwlr_foreign_toplevel_handle_v1_listener kHandle = {
            .title = [](void*, zwlr_foreign_toplevel_handle_v1*, const char*) { },
            .app_id =
                [](void* data, zwlr_foreign_toplevel_handle_v1* changed, const char* appId) {
                    static_cast<Taskbar*>(data)->m_appIds[changed] = appId;
                },
            .output_enter = [](void*, zwlr_foreign_toplevel_handle_v1*, wl_output*) { },
            .output_leave = [](void*, zwlr_foreign_toplevel_handle_v1*, wl_output*) { },
            .state = [](void*, zwlr_foreign_toplevel_handle_v1*, wl_array*) { },
            .done = [](void*, zwlr_foreign_toplevel_handle_v1*) { },
            .closed = [](void*, zwlr_foreign_toplevel_handle_v1*) { },
            .parent = [](void*, zwlr_foreign_toplevel_handle_v1*, zwlr_foreign_toplevel_handle_v1*) { },
        };
        zwlr_foreign_toplevel_handle_v1_add_listener(handle, &kHandle, d);
    }
};

/// A session with one window, "old", which has the focus. The window "new" comes from another client.
struct Session
{
    // The path of a build directory can be too long for the name of a socket.
    QTemporaryDir runtimeDir;
    const QByteArray oldRuntimeDir = qgetenv("XDG_RUNTIME_DIR");
    Compositor comp;
    Client oldClient;
    Client newClient;
    std::unique_ptr<Window> oldWindow;
    std::unique_ptr<Window> newWindow;
    ViewId oldView;
    ViewId newView;
    std::uint64_t nowNs = 100 * Second;

    Session()
    {
        qputenv("XDG_RUNTIME_DIR", runtimeDir.path().toUtf8());
    }

    ~Session()
    {
        qputenv("XDG_RUNTIME_DIR", oldRuntimeDir);
    }

    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    static std::vector<OutputSpec> outputSpecs(int count)
    {
        std::vector<OutputSpec> specs;
        for (int i = 0; i < count; ++i) {
            specs.push_back(OutputSpec{.name = "OUT-" + std::to_string(i + 1),
                                       .width = 1280,
                                       .height = 720,
                                       .x = i * 1280,
                                       .y = 0,
                                       .hasExplicitPosition = true});
        }
        return specs;
    }

    bool init(int outputCount = 1, bool confirmsLock = true)
    {
        std::unique_ptr<IBackend> backend;
        if (confirmsLock) {
            backend = std::make_unique<HeadlessBackend>(outputSpecs(outputCount));
        } else {
            backend = std::make_unique<PresentingMockBackend>(outputSpecs(outputCount));
        }
        if (!comp.init(std::move(backend))) {
            return false;
        }
        comp.setClockOverrideNs(nowNs);
        if (!oldClient.connect(comp) || !newClient.connect(comp)) {
            return false;
        }
        oldWindow = std::make_unique<Window>(oldClient, "old");
        oldView = map(oldClient, *oldWindow);
        if (!oldView.isValid() || !comp.setViewGeometry(oldView, RectI{100, 100, 300, 200})) {
            return false;
        }
        pump();
        return comp.activeView() == oldView && oldWindow->activated;
    }

    void pump()
    {
        oldClient.pump(comp);
        newClient.pump(comp);
    }

    ViewId map(Client& client, Window& window)
    {
        client.pump(comp);
        window.show();
        client.pump(comp);
        const auto& order = comp.stackingOrder();
        return order.empty() ? ViewId{} : order.back();
    }

    /// Open the window "new" and let it ask for the focus, as Qt and Firefox do.
    bool openNew(bool asks = true)
    {
        newWindow = std::make_unique<Window>(newClient, "new");
        newView = map(newClient, *newWindow);
        if (!newView.isValid() || newView == oldView || !comp.setViewGeometry(newView, RectI{700, 100, 300, 200})) {
            return false;
        }
        if (asks) {
            newWindow->askForFocus(comp);
        }
        pump();
        return true;
    }

    void clearLogs()
    {
        pump();
        oldClient.events.clear();
        newClient.events.clear();
        oldWindow->states.clear();
        if (newWindow) {
            newWindow->states.clear();
        }
    }

    void advance(std::uint64_t ns)
    {
        nowNs += ns;
        comp.setClockOverrideNs(nowNs);
        comp.advanceIdleTimers(nowNs);
    }

    void type(std::uint32_t key)
    {
        comp.injectKey(1, key, true);
        comp.injectKey(1, key, false);
    }

    /// Type, move the pointer over both windows, and click.
    void useAllInput()
    {
        type(KEY_A);
        for (const double x : {200.0, 800.0}) {
            comp.injectPointerMotionAbsolute(2, x, 200.0);
            comp.injectPointerButton(3, BTN_LEFT, true);
            comp.injectPointerButton(3, BTN_LEFT, false);
        }
        pump();
    }

    [[nodiscard]] SurfaceId surfaceOf(ViewId view) const
    {
        const ViewHot* const vh = comp.views().hot(view);
        return vh ? vh->surface : SurfaceId{};
    }
};

} // namespace

/// While the session is locked, the compositor records which window is active and tells no window about it. After the
/// unlock, the active window gets the focus.
class TestFocusWhileLocked : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    /// Each way that gives a window the focus. Nothing of it can reach a client before the unlock.
    void testNothingReachesAWindowWhileLocked_data()
    {
        QTest::addColumn<QString>("way");
        QTest::addColumn<int>("policy");
        for (const char* const way : {"request", "focus call", "back and forth", "old closes", "workspace", "taskbar",
                                      "taskbar, minimized", "taskbar, other workspace"}) {
            QTest::newRow(way) << QString::fromLatin1(way) << static_cast<int>(FocusPolicy::Click);
        }
        QTest::newRow("request, focus follows the pointer")
            << QStringLiteral("request") << static_cast<int>(FocusPolicy::FollowMouse);
        QTest::newRow("request, sloppy focus") << QStringLiteral("request") << static_cast<int>(FocusPolicy::Sloppy);
    }

    void testNothingReachesAWindowWhileLocked()
    {
        QFETCH(const QString, way);
        QFETCH(const int, policy);
        Session s;
        QVERIFY(s.init());
        FocusConfig focus = s.comp.input().focusConfig();
        focus.policy = static_cast<FocusPolicy>(policy);
        focus.warpMouseToFocus = true;
        s.comp.setFocusConfig(focus);
        s.comp.injectPointerMotionAbsolute(1, 200.0, 200.0);
        s.comp.injectPointerButton(2, BTN_LEFT, true);
        s.comp.injectPointerButton(2, BTN_LEFT, false);
        s.pump();
        s.oldClient.copyText(s.comp);
        s.advance(2 * Second);
        s.clearLogs();

        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        s.pump();
        QVERIFY(lock.confirmed);
        QVERIFY(lock.client.events.contains(QStringLiteral("keyboard enter lock1")));
        const SurfaceId lockSurface = s.comp.input().keyboardFocus();
        // The windows lose the keyboard and the pointer with the lock.
        QCOMPARE(s.oldClient.events.count(QStringLiteral("keyboard leave old")), 1);
        QCOMPARE(s.oldClient.events.count(QStringLiteral("pointer leave old")), 1);
        s.clearLogs();

        const double lockPointerX = s.comp.input().pointerX();
        QVERIFY(s.openNew(way == QLatin1String("request")));
        Taskbar taskbar;
        if (way.startsWith(QLatin1String("taskbar"))) {
            if (way == QLatin1String("taskbar, minimized")) {
                QVERIFY(s.comp.setViewMinimized(s.newView, true));
            }
            if (way == QLatin1String("taskbar, other workspace")) {
                QVERIFY(s.comp.moveViewToWorkspace(s.newView, s.comp.createWorkspace("other")));
                QVERIFY(!s.comp.isViewVisibleOnActiveWorkspace(s.newView));
            }
            QVERIFY(taskbar.activate(s.comp, "new"));
            QVERIFY(!s.comp.views().hot(s.newView)->minimized);
            QVERIFY(s.comp.isViewVisibleOnActiveWorkspace(s.newView));
        } else if (way == QLatin1String("focus call")) {
            s.comp.focusView(s.newView);
        } else if (way == QLatin1String("back and forth")) {
            s.comp.focusView(s.newView);
            s.comp.focusView(s.oldView);
            s.comp.focusView(ViewId{});
            s.comp.focusView(s.newView);
        } else if (way == QLatin1String("old closes")) {
            s.oldWindow->close();
            s.pump();
        } else if (way == QLatin1String("workspace")) {
            const WorkspaceId other = s.comp.createWorkspace("other");
            QVERIFY(s.comp.moveViewToWorkspace(s.newView, other));
            QVERIFY(s.comp.activateWorkspace(other));
        }
        s.pump();
        QCOMPARE(s.comp.activeView(), s.newView);
        QCOMPARE(s.comp.input().pointerX(), lockPointerX);
        QCOMPARE(s.comp.input().keyboardFocus(), lockSurface);

        s.useAllInput();
        s.advance(Second);
        s.pump();
        lock.client.pump(s.comp);
        QCOMPARE(s.comp.activeView(), s.newView);
        QCOMPARE(s.comp.input().keyboardFocus(), lockSurface);
        QCOMPARE(s.oldClient.events, QStringList());
        QCOMPARE(s.newClient.events, QStringList());
        QVERIFY(!s.newWindow->states.contains(QStringLiteral("active")));
        QVERIFY(!s.oldWindow->states.contains(QStringLiteral("inactive")));
        QCOMPARE(lock.client.events.count(QStringLiteral("key 30 1")), 1);

        s.comp.injectPointerMotionAbsolute(9, 1200.0, 700.0);
        s.clearLogs();
        lock.unlock(s.comp);
        s.pump();
        QVERIFY(!s.comp.isSessionLocked());
        QCOMPARE(s.comp.activeView(), s.newView);
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.newView));
        QCOMPARE(s.newClient.events.count(QStringLiteral("keyboard enter new")), 1);
        QVERIFY(!s.oldClient.events.contains(QStringLiteral("keyboard enter old")));
        QCOMPARE(s.newClient.events.count(QStringLiteral("text input enter new")), 1);
        if (way != QLatin1String("old closes")) {
            QVERIFY(s.newClient.events.contains(QStringLiteral("clipboard offer")));
        }
        QCOMPARE(s.newWindow->states, QStringList{QStringLiteral("active")});
        if (way != QLatin1String("old closes")) {
            QCOMPARE(s.oldWindow->states, QStringList{QStringLiteral("inactive")});
        }
        s.type(KEY_B);
        s.pump();
        QCOMPARE(s.newClient.events.count(QStringLiteral("key 48 1")), 1);
        QVERIFY(!s.oldClient.events.contains(QStringLiteral("key 48 1")));
    }

    /// A lock during which nothing changes gives the old window its keyboard back and sends no new state.
    void testUnlockWithoutAChange()
    {
        Session s;
        QVERIFY(s.init());
        QVERIFY(s.openNew(false));
        s.clearLogs();
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        // The focus goes to the other window and comes back.
        s.comp.focusView(s.newView);
        s.comp.focusView(s.oldView);
        s.clearLogs();
        lock.unlock(s.comp);
        s.pump();
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.oldView));
        QCOMPARE(s.oldClient.events.count(QStringLiteral("keyboard enter old")), 1);
        QCOMPARE(s.oldWindow->states, QStringList());
        QCOMPARE(s.newWindow->states, QStringList());
        QCOMPARE(s.newClient.events, QStringList());
    }

    void testTheUsualRulesDecide_data()
    {
        QTest::addColumn<QString>("request");
        QTest::addColumn<int>("prevention");
        QTest::addColumn<bool>("focused");
        const auto row = [](const char* name, const char* request, FocusStealingPrevention prevention, bool focused) {
            QTest::newRow(name) << QString::fromLatin1(request) << static_cast<int>(prevention) << focused;
        };
        row("none", "first", FocusStealingPrevention::None, true);
        row("low", "first", FocusStealingPrevention::Low, true);
        row("low, no request", "no request", FocusStealingPrevention::Low, false);
        row("low, second request", "second", FocusStealingPrevention::Low, false);
        row("low, the active window is fullscreen", "fullscreen", FocusStealingPrevention::Low, true);
        row("low, another workspace", "workspace", FocusStealingPrevention::Low, false);
        row("medium, the user typed before the lock", "typed before", FocusStealingPrevention::Medium, false);
        row("medium, the user types the password", "typed password", FocusStealingPrevention::Medium, true);
        row("high", "first", FocusStealingPrevention::High, false);
        row("high, with a token of the active window", "token", FocusStealingPrevention::High, true);
        row("extreme", "first", FocusStealingPrevention::Extreme, false);
    }

    /// The lock changes no rule: each row has the same result with a lock and without one.
    void testTheUsualRulesDecide()
    {
        QFETCH(const QString, request);
        QFETCH(const int, prevention);
        QFETCH(const bool, focused);
        for (const bool locks : {false, true}) {
            if (!locks && request == QLatin1String("typed password")) {
                continue;
            }
            Session s;
            QVERIFY(s.init());
            FocusConfig focus = s.comp.input().focusConfig();
            focus.focusStealingPrevention = static_cast<FocusStealingPrevention>(prevention);
            s.comp.setFocusConfig(focus);
            s.comp.injectPointerMotionAbsolute(1, 200.0, 200.0);
            s.comp.injectPointerButton(2, BTN_LEFT, true);
            s.comp.injectPointerButton(2, BTN_LEFT, false);
            s.pump();
            QVERIFY(s.oldClient.lastButtonSerial != 0);
            s.advance(request == QLatin1String("typed before") ? Second / 10 : 5 * Second);
            if (request == QLatin1String("fullscreen")) {
                QVERIFY(s.comp.setViewFullscreen(s.oldView, true));
                s.pump();
            }

            LockScreen lock;
            if (locks) {
                QVERIFY(lock.lock(s.comp));
            }
            if (request == QLatin1String("typed password")) {
                s.type(KEY_A);
            }
            QVERIFY(s.openNew(false));
            if (request == QLatin1String("workspace")) {
                QVERIFY(s.comp.moveViewToWorkspace(s.newView, s.comp.createWorkspace("other")));
            }
            if (request == QLatin1String("second")) {
                s.newWindow->askForFocus(s.comp);
                s.comp.focusView(s.oldView);
            }
            if (request != QLatin1String("no request")) {
                s.newWindow->askForFocus(s.comp, request == QLatin1String("token") ? s.oldWindow.get() : nullptr);
            }
            const bool urgent = !focused && request != QLatin1String("no request");
            QCOMPARE(s.comp.activeView(), focused ? s.newView : s.oldView);
            QCOMPARE(s.comp.views().hot(s.newView)->urgent, urgent);
            if (locks) {
                lock.unlock(s.comp);
            }
            s.pump();
            QCOMPARE(s.comp.activeView(), focused ? s.newView : s.oldView);
            QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.comp.activeView()));
            QCOMPARE(s.comp.views().hot(s.newView)->urgent, urgent);
            QCOMPARE(s.newWindow->activated, focused);
            QCOMPARE(s.oldWindow->activated, !focused);
        }
    }

    void testWindowsCloseBeforeTheUnlock_data()
    {
        QTest::addColumn<bool>("newCloses");
        QTest::addColumn<bool>("oldCloses");
        QTest::newRow("new") << true << false;
        QTest::newRow("old") << false << true;
        QTest::newRow("both") << true << true;
    }

    void testWindowsCloseBeforeTheUnlock()
    {
        QFETCH(const bool, newCloses);
        QFETCH(const bool, oldCloses);
        Session s;
        QVERIFY(s.init());
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        QVERIFY(s.openNew());
        QCOMPARE(s.comp.activeView(), s.newView);
        s.clearLogs();
        if (newCloses) {
            s.newWindow->close();
        }
        if (oldCloses) {
            s.oldWindow->close();
        }
        s.pump();
        const ViewId expected = !newCloses ? s.newView : !oldCloses ? s.oldView : ViewId{};
        QCOMPARE(s.comp.activeView(), expected);
        QCOMPARE(s.oldClient.events, QStringList());
        QCOMPARE(s.newClient.events, QStringList());
        lock.unlock(s.comp);
        s.pump();
        QCOMPARE(s.comp.activeView(), expected);
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(expected));
        if (!newCloses) {
            QVERIFY(s.newWindow->activated);
        } else if (!oldCloses) {
            QVERIFY(s.oldWindow->activated);
        }
    }

    /// The old window hides and shows again during the lock. It must not come back with the activated state.
    void testOldWindowShowsAgainWhileLocked()
    {
        Session s;
        QVERIFY(s.init());
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        QVERIFY(s.openNew());
        s.clearLogs();
        s.oldWindow->hide();
        s.pump();
        wl_surface_commit(s.oldWindow->surface);
        s.pump();
        s.oldWindow->show();
        s.pump();
        QVERIFY(s.comp.views().hot(s.oldView)->mapped);
        QCOMPARE(s.comp.activeView(), s.newView);
        QVERIFY(!s.oldWindow->activated);
        // The window gets the focus again, so the unlock has to send the state that it lost.
        s.comp.focusView(s.oldView);
        s.pump();
        QVERIFY(!s.oldWindow->activated);
        lock.unlock(s.comp);
        s.pump();
        QVERIFY(s.oldWindow->activated);
        QVERIFY(!s.newWindow->activated);
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.oldView));
    }

    /// The last of several windows gets the focus, and the others hear nothing.
    void testSeveralNewWindows()
    {
        Session s;
        QVERIFY(s.init());
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        QVERIFY(s.openNew());
        Window second(s.newClient, "second");
        const ViewId secondView = s.map(s.newClient, second);
        second.askForFocus(s.comp);
        Window third(s.newClient, "third");
        const ViewId thirdView = s.map(s.newClient, third);
        third.askForFocus(s.comp);
        QCOMPARE(s.comp.activeView(), thirdView);
        QCOMPARE(s.newClient.events, QStringList());
        third.close();
        s.pump();
        QCOMPARE(s.comp.activeView(), secondView);
        lock.unlock(s.comp);
        s.pump();
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(secondView));
        QCOMPARE(s.newClient.events.filter(QStringLiteral("keyboard enter")),
                 QStringList{QStringLiteral("keyboard enter second")});
        QVERIFY(second.activated);
        QVERIFY(!s.newWindow->states.contains(QStringLiteral("active")));
        QVERIFY(!s.oldWindow->activated);
    }

    /// The workspace changes while the session is locked, and the old window is no longer shown.
    void testWorkspaceChangesWhileLocked()
    {
        Session s;
        QVERIFY(s.init());
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        QVERIFY(s.comp.activateWorkspace(s.comp.createWorkspace("empty")));
        s.clearLogs();
        QCOMPARE(s.comp.activeView(), ViewId{});
        lock.unlock(s.comp);
        s.pump();
        QCOMPARE(s.comp.activeView(), ViewId{});
        QCOMPARE(s.comp.input().keyboardFocus(), SurfaceId{});
        QCOMPARE(s.oldClient.events, QStringList());
        QVERIFY(!s.oldWindow->activated);
    }

    /// The user types on the second output. A new window must not move the keyboard to the first lock surface.
    void testTwoOutputs()
    {
        Session s;
        QVERIFY(s.init(2));
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        s.comp.injectPointerMotionAbsolute(1, 1800.0, 300.0);
        s.comp.injectPointerButton(2, BTN_LEFT, true);
        s.comp.injectPointerButton(2, BTN_LEFT, false);
        lock.client.pump(s.comp);
        const QStringList enters = lock.client.events.filter(QStringLiteral("keyboard enter"));
        QCOMPARE(enters.size(), 2);
        const SurfaceId typedOn = s.comp.input().keyboardFocus();
        lock.redraw(s.comp);
        QVERIFY(s.openNew());
        QVERIFY(s.comp.setViewGeometry(s.newView, RectI{1400, 100, 300, 200}));
        s.pump();
        lock.client.pump(s.comp);
        QCOMPARE(s.comp.activeView(), s.newView);
        QCOMPARE(s.comp.input().keyboardFocus(), typedOn);
        QCOMPARE(lock.client.events.filter(QStringLiteral("keyboard enter")), enters);
        QCOMPARE(s.newClient.events, QStringList());
        lock.unlock(s.comp);
        s.pump();
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.newView));
        QVERIFY(s.newWindow->activated);
        QVERIFY(!s.oldWindow->activated);
    }

    void testLockClientCrashes_data()
    {
        QTest::addColumn<bool>("confirmed");
        QTest::newRow("after the lock is complete") << true;
        QTest::newRow("before the lock is complete") << false;
    }

    /// A crash after the lock is complete must keep the session locked. A crash before that ends the lock.
    void testLockClientCrashes()
    {
        QFETCH(const bool, confirmed);
        Session s;
        QVERIFY(s.init(1, confirmed));
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        QCOMPARE(lock.confirmed, confirmed);
        QVERIFY(s.openNew());
        s.clearLogs();
        lock.crash(s.comp);
        s.pump();
        QCOMPARE(s.comp.isSessionLocked(), confirmed);
        QCOMPARE(s.comp.activeView(), s.newView);
        if (confirmed) {
            s.comp.focusView(s.oldView);
            s.comp.focusView(s.newView);
            s.useAllInput();
            QCOMPARE(s.comp.input().keyboardFocus(), SurfaceId{});
            QCOMPARE(s.oldClient.events, QStringList());
            QCOMPARE(s.newClient.events, QStringList());
            QVERIFY(!s.newWindow->activated);
            s.comp.setSessionLocked(false);
            s.pump();
        }
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.newView));
        QCOMPARE(s.newClient.events.count(QStringLiteral("keyboard enter new")), 1);
        QVERIFY(s.newWindow->activated);
        QVERIFY(!s.oldWindow->activated);
    }

    /// The pointer rests over the old window. The unlock is no pointer motion, so the new window keeps the focus.
    void testPointerDoesNotTakeTheFocusBack_data()
    {
        QTest::addColumn<int>("delayMs");
        QTest::newRow("no delay") << 0;
        QTest::newRow("delay") << 200;
    }

    void testPointerDoesNotTakeTheFocusBack()
    {
        QFETCH(const int, delayMs);
        Session s;
        QVERIFY(s.init());
        FocusConfig focus = s.comp.input().focusConfig();
        focus.policy = FocusPolicy::FollowMouse;
        focus.focusFollowsMouseDelayMs = static_cast<std::uint32_t>(delayMs);
        s.comp.setFocusConfig(focus);
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        QVERIFY(s.openNew());
        s.comp.injectPointerMotionAbsolute(1, 200.0, 200.0);
        lock.unlock(s.comp);
        s.advance(Second);
        s.pump();
        QCOMPARE(s.comp.activeView(), s.newView);
        QCOMPARE(s.comp.input().pointerFocus(), s.surfaceOf(s.oldView));
        s.comp.injectPointerMotionAbsolute(2, 210.0, 200.0);
        s.advance(Second);
        s.pump();
        QCOMPARE(s.comp.activeView(), s.oldView);
    }

    /// The rules refuse the focus to a new window that opens under the pointer. The unlock must not give it either.
    void testPointerGivesNoFocusToARefusedWindow()
    {
        Session s;
        QVERIFY(s.init());
        FocusConfig focus = s.comp.input().focusConfig();
        focus.policy = FocusPolicy::Sloppy;
        focus.focusStealingPrevention = FocusStealingPrevention::Extreme;
        s.comp.setFocusConfig(focus);
        s.comp.injectPointerMotionAbsolute(1, 800.0, 200.0);
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        QVERIFY(s.openNew());
        lock.unlock(s.comp);
        s.comp.applyCommits();
        s.pump();
        QCOMPARE(s.comp.activeView(), s.oldView);
        QVERIFY(s.comp.views().hot(s.newView)->urgent);
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.oldView));
    }

    /// The active window goes behind another tab during the lock. The tab that shows gets its own layout.
    void testActiveWindowIsAHiddenTab()
    {
        Session s;
        QVERIFY(s.init());
        KeyboardConfig kb = s.comp.input().keyboardConfig();
        kb.layout = "us,de";
        kb.perWindowLayout = true;
        QVERIFY(s.comp.setKeyboardConfig(kb));
        QVERIFY(s.openNew(false));
        QVERIFY(s.comp.input().keymap().setActiveGroup(1));
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        QVERIFY(s.comp.input().keymap().setActiveGroup(0));
        const TabGroupId group = s.comp.createTabGroup(s.newView);
        QVERIFY(s.comp.addViewToTabGroup(group, s.oldView));
        lock.unlock(s.comp);
        s.pump();
        QCOMPARE(s.comp.activeView(), s.newView);
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.newView));
        QCOMPARE(s.comp.input().keymap().wireState().group, 0U);
        QVERIFY(s.newWindow->activated);
        QVERIFY(!s.oldWindow->activated);
        // The hidden tab keeps its layout from before the lock.
        QVERIFY(s.comp.activateTabInGroup(group, s.oldView));
        QCOMPARE(s.comp.activeView(), s.oldView);
        QCOMPARE(s.comp.input().keymap().wireState().group, 1U);
    }

    /// The pointer rests on no window, so no window is active. The unlock keeps it so.
    void testNoActiveWindowUnderThePointer()
    {
        Session s;
        QVERIFY(s.init());
        FocusConfig focus = s.comp.input().focusConfig();
        focus.policy = FocusPolicy::FollowMouse;
        s.comp.setFocusConfig(focus);
        s.comp.injectPointerMotionAbsolute(1, 200.0, 200.0);
        s.comp.injectPointerMotionAbsolute(2, 1200.0, 700.0);
        QCOMPARE(s.comp.activeView(), ViewId{});
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        lock.unlock(s.comp);
        s.pump();
        QCOMPARE(s.comp.activeView(), ViewId{});
        QCOMPARE(s.comp.input().keyboardFocus(), SurfaceId{});
        QVERIFY(!s.oldWindow->activated);
    }

    /// The lock shows a panel that a fullscreen window hides. The unlock hides it again, under a pointer that rests.
    void testPanelUnderAFullscreenWindow()
    {
        Session s;
        QVERIFY(s.init());
        FocusConfig focus = s.comp.input().focusConfig();
        focus.policy = FocusPolicy::FollowMouse;
        s.comp.setFocusConfig(focus);
        Panel panel(s.oldClient);
        s.pump();
        QVERIFY(s.comp.setViewFullscreen(s.oldView, true));
        s.pump();
        s.oldWindow->show(1280, 720);
        s.pump();
        s.comp.applyCommits();
        const LayerSurfaceId panelId = s.comp.layerSurfaces().ids().front();
        QVERIFY(s.comp.layerSurfaces().hot(panelId)->hiddenByFullscreen);
        s.comp.injectPointerMotionAbsolute(1, 200.0, 200.0);
        QCOMPARE(s.comp.activeView(), s.oldView);
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        QVERIFY(s.openNew());
        s.comp.applyCommits();
        QVERIFY(!s.comp.layerSurfaces().hot(panelId)->hiddenByFullscreen);
        lock.unlock(s.comp);
        s.comp.applyCommits();
        s.pump();
        QVERIFY(s.comp.layerSurfaces().hot(panelId)->hiddenByFullscreen);
        QCOMPARE(s.comp.activeView(), s.newView);
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.newView));
    }

    /// The pointer goes to the new window with the unlock, as it does without a lock.
    void testPointerWarpsWithTheUnlock()
    {
        Session s;
        QVERIFY(s.init());
        FocusConfig focus = s.comp.input().focusConfig();
        focus.warpMouseToFocus = true;
        s.comp.setFocusConfig(focus);
        s.comp.injectPointerMotionAbsolute(1, 200.0, 200.0);
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        QVERIFY(s.openNew());
        QCOMPARE(s.comp.input().pointerX(), 200.0);
        lock.unlock(s.comp);
        s.pump();
        QCOMPARE(s.comp.input().pointerX(), 850.0);
        QCOMPARE(s.comp.input().pointerFocus(), s.surfaceOf(s.newView));
    }

    /// Each window has its own keyboard layout. The lock screen keeps the layout that the user types with.
    void testKeyboardLayoutOfEachWindow()
    {
        Session s;
        QVERIFY(s.init());
        KeyboardConfig kb = s.comp.input().keyboardConfig();
        kb.layout = "us,de,fr";
        kb.perWindowLayout = true;
        QVERIFY(s.comp.setKeyboardConfig(kb));
        QVERIFY(s.comp.input().keymap().setActiveGroup(1));
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        QVERIFY(s.comp.input().keymap().setActiveGroup(2));
        QVERIFY(s.openNew());
        QCOMPARE(s.comp.activeView(), s.newView);
        QCOMPARE(s.comp.input().keymap().wireState().group, 2U);
        lock.unlock(s.comp);
        s.pump();
        QCOMPARE(s.comp.input().keymap().wireState().group, 0U);
        QCOMPARE(s.newClient.group, 0U);
        // The old window has the layout from before the lock, not the one of the lock screen.
        s.comp.focusView(s.oldView);
        QCOMPARE(s.comp.input().keymap().wireState().group, 1U);
        // The window also gets its layout back when it stays active.
        LockScreen second;
        QVERIFY(second.lock(s.comp));
        QVERIFY(s.comp.input().keymap().setActiveGroup(2));
        second.unlock(s.comp);
        s.pump();
        QCOMPARE(s.comp.activeView(), s.oldView);
        QCOMPARE(s.comp.input().keymap().wireState().group, 1U);
    }

    /// An X11 window takes the X11 focus when it hears that it is active, so it hears it after the unlock.
    void testX11Window()
    {
        Session s;
        QVERIFY(s.init());
        std::vector<std::pair<ViewId, bool>> calls;
        XwaylandHooks hooks;
        hooks.userData = &calls;
        hooks.onViewActivated = [](void* d, ViewId view, bool active) {
            static_cast<std::vector<std::pair<ViewId, bool>>*>(d)->emplace_back(view, active);
        };
        s.comp.setXwaylandHooks(hooks);
        const auto resetHooks = qScopeGuard([&s] {
            s.comp.setXwaylandHooks(XwaylandHooks{});
        });
        const ViewId x11 =
            s.comp.createXwaylandView(SurfaceId{}, RectI{700, 100, 300, 200}, "X11", "app.x11", ViewSizeHints{});
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        s.comp.setXwaylandViewMapped(x11, true);
        s.comp.focusView(x11);
        QCOMPARE(s.comp.activeView(), x11);
        QVERIFY(calls.empty());
        lock.unlock(s.comp);
        s.pump();
        QCOMPARE(calls.size(), std::size_t{1});
        QCOMPARE(calls.front().first, x11);
        QVERIFY(calls.front().second);
        QVERIFY(!s.oldWindow->activated);

        // The X server takes the focus from a window that hides, so the unlock has to give it again.
        calls.clear();
        LockScreen second;
        QVERIFY(second.lock(s.comp));
        s.comp.focusView(s.oldView);
        QVERIFY(calls.empty());
        s.comp.setXwaylandViewMapped(x11, false);
        s.comp.setXwaylandViewMapped(x11, true);
        s.comp.focusView(x11);
        QCOMPARE(calls.size(), std::size_t{1});
        QVERIFY(!calls.front().second);
        second.unlock(s.comp);
        QCOMPARE(calls.size(), std::size_t{2});
        QCOMPARE(calls.back().first, x11);
        QVERIFY(calls.back().second);
        s.comp.destroyXwaylandView(x11);
    }

    /// The observers hear of the change at once, so that placement and plugins know which window is active.
    void testObserversHearOfTheChange()
    {
        Session s;
        QVERIFY(s.init());
        std::vector<ViewId> seen;
        PlacementObserver observer;
        observer.userData = &seen;
        observer.onViewFocusChanged = [](void* d, ViewId view) {
            static_cast<std::vector<ViewId>*>(d)->push_back(view);
        };
        s.comp.setPlacementObserver(observer);
        const auto resetObserver = qScopeGuard([&s] {
            s.comp.setPlacementObserver(PlacementObserver{});
        });
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        QVERIFY(s.openNew());
        QCOMPARE(seen, std::vector<ViewId>{s.newView});
        lock.unlock(s.comp);
        QCOMPARE(seen, std::vector<ViewId>{s.newView});
    }
};

QTEST_GUILESS_MAIN(TestFocusWhileLocked)

#include "test_focus_while_locked.moc"
