// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Clients and a session with windows, for the tests of a locked session.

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

namespace Phosphor::LockTest {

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

    [[nodiscard]] bool canConfigureOutputs() const noexcept override
    {
        return sessionActive;
    }

    bool applyOutputConfiguration(const std::vector<OutputConfigProposal>& proposals, bool commit) override
    {
        lastWasCommit = commit;
        configurations.push_back(proposals);
        return acceptsConfigurations;
    }

    [[nodiscard]] std::vector<InputDeviceInfo> listInputDevices() const override
    {
        return inputDevices;
    }

    std::vector<InputDeviceInfo> inputDevices;
    std::vector<std::vector<OutputConfigProposal>> configurations;
    bool acceptsConfigurations = true;
    bool lastWasCommit = false;
    /// False while another virtual terminal is active.
    bool sessionActive = true;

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
    /// The keys that the last keyboard enter names as held.
    std::vector<std::uint32_t> heldAtEnter;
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
            wmBase = static_cast<xdg_wm_base*>(wl_registry_bind(reg, name, &xdg_wm_base_interface, 3));
        } else if (iface == xdg_activation_v1_interface.name) {
            activation = static_cast<xdg_activation_v1*>(wl_registry_bind(reg, name, &xdg_activation_v1_interface, 1));
        } else if (iface == ext_session_lock_manager_v1_interface.name) {
            lockManager = static_cast<ext_session_lock_manager_v1*>(
                wl_registry_bind(reg, name, &ext_session_lock_manager_v1_interface, 1));
        } else if (iface == zwlr_layer_shell_v1_interface.name) {
            // Version 4 has the keyboard on demand.
            layerShell = static_cast<zwlr_layer_shell_v1*>(
                wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface, std::min<std::uint32_t>(version, 4)));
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
                    [](void* d, wl_keyboard*, std::uint32_t, wl_surface* s, wl_array* keys) {
                        const auto* const first = static_cast<const std::uint32_t*>(keys->data);
                        static_cast<Client*>(d)->heldAtEnter.assign(first, first + keys->size / sizeof(std::uint32_t));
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

    void setTitle(const char* title)
    {
        xdg_toplevel_set_title(m_toplevel, title);
    }

    /// Makes this window a dialog of @p parent, a window of the same client.
    void setParent(const Window& parent)
    {
        xdg_toplevel_set_parent(m_toplevel, parent.m_toplevel);
    }

    [[nodiscard]] xdg_surface* xdgSurface() const
    {
        return m_xdgSurface;
    }

    void setSizeLimits(std::int32_t minWidth, std::int32_t minHeight, std::int32_t maxWidth, std::int32_t maxHeight)
    {
        xdg_toplevel_set_min_size(m_toplevel, minWidth, minHeight);
        xdg_toplevel_set_max_size(m_toplevel, maxWidth, maxHeight);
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

/// A menu of 200x100 whose top left corner is at (@p x, @p y) in its parent, a window or a menu. Without a @p parent,
/// it is a menu of @p layer.
class Menu
{
public:
    Menu(Client& client, xdg_surface* parent, std::int32_t x, std::int32_t y, zwlr_layer_surface_v1* layer = nullptr)
        : surface(wl_compositor_create_surface(client.compositor))
        , m_buffer(client.createBuffer(200, 100))
        , m_xdgSurface(xdg_wm_base_get_xdg_surface(client.wmBase, surface))
    {
        wl_surface_set_user_data(surface, &m_name);
        static const xdg_surface_listener kSurface = {
            .configure =
                [](void* d, xdg_surface* xs, std::uint32_t serial) {
                    auto* const self = static_cast<Menu*>(d);
                    xdg_surface_ack_configure(xs, serial);
                    wl_surface_attach(self->surface, self->m_buffer, 0, 0);
                    wl_surface_commit(self->surface);
                },
        };
        xdg_surface_add_listener(m_xdgSurface, &kSurface, this);
        xdg_positioner* const positioner = xdg_wm_base_create_positioner(client.wmBase);
        xdg_positioner_set_size(positioner, 200, 100);
        xdg_positioner_set_anchor_rect(positioner, x, y, 1, 1);
        xdg_positioner_set_anchor(positioner, XDG_POSITIONER_ANCHOR_TOP_LEFT);
        xdg_positioner_set_gravity(positioner, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
        m_popup = xdg_surface_get_popup(m_xdgSurface, parent, positioner);
        xdg_positioner_destroy(positioner);
        static const xdg_popup_listener kPopup = []() {
            xdg_popup_listener l{};
            l.configure = [](void*, xdg_popup*, std::int32_t, std::int32_t, std::int32_t, std::int32_t) { };
            l.popup_done = [](void* d, xdg_popup*) {
                static_cast<Menu*>(d)->dismissed = true;
            };
            l.repositioned = [](void*, xdg_popup*, std::uint32_t) { };
            return l;
        }();
        xdg_popup_add_listener(m_popup, &kPopup, this);
        if (layer) {
            zwlr_layer_surface_v1_get_popup(layer, m_popup);
        }
        wl_surface_commit(surface);
    }

    Menu(const Menu&) = delete;
    Menu& operator=(const Menu&) = delete;

    ~Menu()
    {
        xdg_popup_destroy(m_popup);
        xdg_surface_destroy(m_xdgSurface);
        wl_surface_destroy(surface);
        wl_buffer_destroy(m_buffer);
    }

    [[nodiscard]] xdg_surface* xdgSurface() const
    {
        return m_xdgSurface;
    }

    wl_surface* surface = nullptr;
    bool dismissed = false;

private:
    std::string m_name = "menu";
    wl_buffer* m_buffer = nullptr;
    xdg_surface* m_xdgSurface = nullptr;
    xdg_popup* m_popup = nullptr;
};

/// A bar on the top layer, at the top edge by default, that takes no keyboard.
class Panel
{
public:
    explicit Panel(Client& client, std::int32_t exclusiveZone = 0, std::int32_t width = 1280, std::int32_t height = 40,
                   std::uint32_t anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP, wl_output* output = nullptr,
                   std::uint32_t layer = ZWLR_LAYER_SHELL_V1_LAYER_TOP)
        : m_client(client)
        , m_width(width)
        , m_height(height)
        , m_surface(wl_compositor_create_surface(client.compositor))
        , m_layer(zwlr_layer_shell_v1_get_layer_surface(client.layerShell, m_surface, output, layer, "panel"))
    {
        wl_surface_set_user_data(m_surface, &m_name);
        static const zwlr_layer_surface_v1_listener kListener = {
            .configure =
                [](void* d, zwlr_layer_surface_v1* configured, std::uint32_t serial, std::uint32_t, std::uint32_t) {
                    auto* const self = static_cast<Panel*>(d);
                    zwlr_layer_surface_v1_ack_configure(configured, serial);
                    if (!self->m_buffer) {
                        self->m_buffer = self->m_client.createBuffer(self->m_width, self->m_height);
                    }
                    wl_surface_attach(self->m_surface, self->m_buffer, 0, 0);
                    wl_surface_commit(self->m_surface);
                },
            .closed = [](void*, zwlr_layer_surface_v1*) { },
        };
        zwlr_layer_surface_v1_add_listener(m_layer, &kListener, this);
        zwlr_layer_surface_v1_set_anchor(m_layer, anchor);
        zwlr_layer_surface_v1_set_size(m_layer, static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height));
        zwlr_layer_surface_v1_set_exclusive_zone(m_layer, exclusiveZone);
        wl_surface_commit(m_surface);
    }

    Panel(const Panel&) = delete;
    Panel& operator=(const Panel&) = delete;

    /// Makes @p popup, which has no parent, a menu of this panel.
    void adopt(xdg_popup* popup)
    {
        zwlr_layer_surface_v1_get_popup(m_layer, popup);
    }

    [[nodiscard]] zwlr_layer_surface_v1* layerSurface() const
    {
        return m_layer;
    }

    void hide()
    {
        wl_surface_attach(m_surface, nullptr, 0, 0);
        wl_surface_commit(m_surface);
    }

    void setLayer(std::uint32_t layer)
    {
        zwlr_layer_surface_v1_set_layer(m_layer, layer);
        wl_surface_commit(m_surface);
    }

    /// A click gives the keyboard to the surface.
    void takeKeyboardOnDemand()
    {
        setKeyboard(ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND);
    }

    void setKeyboard(std::uint32_t interactivity)
    {
        zwlr_layer_surface_v1_set_keyboard_interactivity(m_layer, interactivity);
        wl_surface_commit(m_surface);
    }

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
    std::int32_t m_width = 0;
    std::int32_t m_height = 0;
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
            .finished =
                [](void* d, ext_session_lock_v1*) {
                    static_cast<LockScreen*>(d)->finished = true;
                },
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

    /// Give up the lock with `destroy`, which a client can send before it got `locked`.
    void giveUp(Compositor& comp)
    {
        ext_session_lock_v1_destroy(m_lock);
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
    /// The compositor sent `locked`.
    bool confirmed = false;
    /// The compositor sent `finished`.
    bool finished = false;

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
        return init(std::move(backend));
    }

    bool init(std::unique_ptr<IBackend> backend)
    {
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
        // The new window is not on top when another one stays above.
        const auto all = comp.views().ids();
        const auto newest = std::ranges::max_element(all, {}, [this](ViewId id) {
            return comp.views().hot(id)->openSerial;
        });
        return newest == all.end() ? ViewId{} : *newest;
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

} // namespace Phosphor::LockTest
