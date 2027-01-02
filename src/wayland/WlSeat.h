// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>
#include <core/Input.h>
#include <core/RectRegion.h>

#include <wayland-server-core.h>

#include <array>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

namespace Phosphor {

class Compositor;

/**
 * @brief Implements Phase 4 Wayland seat and input protocols:
 *   - wl_seat (up to v11), wl_pointer (up to v11), wl_keyboard (up to v11), wl_touch (up to v11)
 *   - zwp_relative_pointer_manager_v1 (v1)
 *   - zwp_pointer_constraints_v1 (v1: lock_pointer, confine_pointer)
 *   - wp_cursor_shape_manager_v1 (up to v2)
 *   - zwp_keyboard_shortcuts_inhibit_manager_v1 (v1)
 *   - zwp_virtual_keyboard_manager_v1 (v1, privileged)
 *   - zwlr_virtual_pointer_manager_v1 (v2, privileged)
 *
 * Owns all resource bindings as member maps (destroyed after Display::destroy).
 */
class WlSeatGlobal
{
public:
    WlSeatGlobal() = default;
    ~WlSeatGlobal();

    WlSeatGlobal(const WlSeatGlobal&) = delete;
    WlSeatGlobal& operator=(const WlSeatGlobal&) = delete;

    [[nodiscard]] bool init(Compositor& compositor, wl_display* display);
    void destroy();
    void clearBindings();

    /// Returns true if @p global is one of the privileged virtual-input globals.
    [[nodiscard]] bool isPrivilegedGlobal(const wl_global* global) const noexcept;

    // ── Keyboard delivery ────────────────────────────────────────────────
    void broadcastKeymap();
    void broadcastRepeatInfo();
    void setKeyboardFocus(SurfaceId surfaceId);
    /// No client gets the release of a key that a virtual keyboard holds now.
    void hideHeldVirtualKeys();
    void sendKey(std::uint32_t timeMs, std::uint32_t evdevKeycode, bool pressed);
    void sendKeyRepeat(std::uint32_t timeMs, std::uint32_t evdevKeycode);
    /// Sends @p mods to the client with the keyboard. The target of a drag hears of them too.
    void sendModifiers(const XkbModifierWireState& mods);
    /// What the client with the keyboard heard last, also from a virtual keyboard or an input method.
    [[nodiscard]] const XkbModifierWireState& modifiers() const noexcept
    {
        return m_sentModifiers;
    }
    /// Sends @p mods to @p client, also when it does not have the keyboard.
    void sendModifiersTo(wl_client* client, const XkbModifierWireState& mods);

    // ── Pointer delivery ─────────────────────────────────────────────────
    void setPointerFocus(SurfaceId surfaceId, double localX, double localY);
    void sendPointerMotion(std::uint32_t timeMs, double localX, double localY);
    void sendPointerWarp(double localX, double localY);
    void sendRelativeMotion(std::uint64_t timeUsec, double dx, double dy, double dxUnaccel, double dyUnaccel);
    void sendPointerButton(std::uint32_t timeMs, std::uint32_t button, bool pressed);
    void sendPointerAxis(std::uint32_t timeMs, std::uint32_t axis, double value);
    void sendPointerAxisSource(std::uint32_t source);
    void sendPointerAxisStop(std::uint32_t timeMs, std::uint32_t axis);
    void sendPointerAxisDiscrete(std::uint32_t axis, std::int32_t discrete);
    void sendPointerAxisValue120(std::uint32_t axis, std::int32_t value120);
    void sendPointerFrame();

    // ── Touch delivery ───────────────────────────────────────────────────
    void setHasTouchCapability(bool hasTouch);
    [[nodiscard]] bool hasTouchCapability() const noexcept
    {
        return m_hasTouchCapability;
    }
    [[nodiscard]] wl_client* clientForSurface(SurfaceId surfaceId) const noexcept
    {
        return surfaceClient(surfaceId);
    }
    std::uint32_t sendTouchDown(SurfaceId surfaceId, std::uint32_t timeMs, std::int32_t touchId, double localX,
                                double localY);
    void sendTouchMotion(SurfaceId surfaceId, std::uint32_t timeMs, std::int32_t touchId, double localX, double localY);
    std::uint32_t sendTouchUp(SurfaceId surfaceId, std::uint32_t timeMs, std::int32_t touchId);
    void sendTouchFrame();
    void sendTouchFrame(SurfaceId surfaceId);
    void sendTouchCancel(SurfaceId surfaceId);
    void sendTouchCancelToClient(wl_client* client);

    /// Returns true if @p serial matches the last pointer button press sent to @p client.
    [[nodiscard]] bool matchesLastButtonPress(wl_client* client, std::uint32_t serial,
                                              std::uint32_t* outButton = nullptr) const noexcept;

    /// Remembers a serial that @p client got with an input or focus event. A press gives the attention of the user to
    /// @p client, so it makes the serials of the other clients too old.
    void recordInputSerial(wl_client* client, std::uint32_t serial, bool press = false) noexcept;
    /// A press that no client gets, but that is for the client of @p surfaceId: on the title bar of its window, or a
    /// key that an input method takes. It makes the serials of the other clients too old.
    void recordPressFor(SurfaceId surfaceId) noexcept;
    /// Returns true if @p client got @p serial with one of its last events (a button, a key, an enter or a tablet
    /// tool), and the user pressed nothing in another client since. The serial of the enter that gave @p client the
    /// keyboard focus counts as long as it has that focus.
    [[nodiscard]] bool isRecentInputSerial(wl_client* client, std::uint32_t serial) const noexcept;

    /// Returns true if @p pointerRes belongs to this seat for @p client and @p serial matches
    /// an enter serial delivered to @p client during its current pointer focus.
    [[nodiscard]] bool matchesPointerWarpSerial(wl_resource* pointerRes, wl_client* client,
                                                std::uint32_t serial) const noexcept;

    // ── Pointer constraints & shortcut inhibitors ────────────────────────
    [[nodiscard]] bool isPointerLocked() const noexcept;
    [[nodiscard]] bool clampConfinedPointer(double& globalX, double& globalY) const noexcept;
    [[nodiscard]] bool isShortcutsInhibited(SurfaceId surfaceId) const noexcept;
    void onPointerMoved(double globalX, double globalY);
    void onSurfaceCommitted(SurfaceId surfaceId);
    void onSurfaceDestroyed(SurfaceId surfaceId);
    void onSurfaceUnmapped(SurfaceId surfaceId);

    static constexpr std::uint32_t SeatVersion = 11;
    static constexpr std::uint32_t RelativePointerVersion = 1;
    static constexpr std::uint32_t PointerConstraintsVersion = 1;
    static constexpr std::uint32_t CursorShapeVersion = 2;
    static constexpr std::uint32_t ShortcutsInhibitVersion = 1;
    static constexpr std::uint32_t VirtualKeyboardVersion = 1;
    static constexpr std::uint32_t VirtualPointerVersion = 2;

private:
    struct SeatResourceBinding
    {
        WlSeatGlobal* owner = nullptr;
        wl_client* client = nullptr;
        wl_resource* resource = nullptr;
        bool hasEnterSerial = false;
        std::uint32_t lastEnterSerial = 0;
        bool everAdvertisedTouch = false;
    };

    struct CursorShapeDeviceBinding
    {
        WlSeatGlobal* owner = nullptr;
        wl_client* client = nullptr;
        SeatResourceBinding* pointerBinding = nullptr;
        wl_resource* tabletToolRes = nullptr;
        wl_listener tabletToolDestroyListener{};
    };

    struct ConstraintBinding
    {
        WlSeatGlobal* owner = nullptr;
        wl_client* client = nullptr;
        wl_resource* resource = nullptr;
        SurfaceId surface;
        bool isLock = false;
        bool oneshot = false;
        bool active = false;
        bool defunct = false;
        bool hasRegion = false;
        RectRegion region;
        bool hasCursorHint = false;
        double cursorHintX = 0.0;
        double cursorHintY = 0.0;
        bool pendingRegionChanged = false;
        bool pendingHasRegion = false;
        RectRegion pendingRegion;
        bool pendingCursorHintChanged = false;
        double pendingCursorHintX = 0.0;
        double pendingCursorHintY = 0.0;
    };

    struct InhibitorBinding
    {
        WlSeatGlobal* owner = nullptr;
        wl_client* client = nullptr;
        wl_resource* resource = nullptr;
        SurfaceId surface;
        bool active = false;
    };

    struct VirtualKeyboardBinding
    {
        WlSeatGlobal* owner = nullptr;
        bool hasKeymap = false;
        std::vector<std::uint32_t> pressedKeys;
        /// The keys of pressedKeys whose release no client gets.
        std::vector<std::uint32_t> hiddenKeys;
    };

    struct VirtualPointerBinding
    {
        WlSeatGlobal* owner = nullptr;
        OutputId boundOutput;
        std::vector<std::uint32_t> pressedButtons;
    };

    void sendKeymapToKeyboard(wl_resource* keyboardRes);
    void sendRepeatInfoToKeyboard(wl_resource* keyboardRes);
    void sendKeyboardEnterToClient(wl_client* client, wl_resource* surfaceRes, std::uint32_t serial);
    void sendPointerEnterToClient(wl_client* client, wl_resource* surfaceRes, double localX, double localY,
                                  std::uint32_t serial);
    [[nodiscard]] std::uint32_t seatCapabilities() const noexcept;
    void markTouchClientDirty(wl_client* client);
    void recordPointerFocusEnterSerial(wl_client* client, std::uint32_t serial) noexcept;
    void clearPointerFocusEnterSerials() noexcept;
    [[nodiscard]] bool constraintContainsPointer(const ConstraintBinding& c, double globalX,
                                                 double globalY) const noexcept;
    void activateConstraintForFocus(SurfaceId pointerFocus);
    void deactivateConstraint(ConstraintBinding& c, bool sendEvent, bool applyCursorHint = true,
                              bool sendHintMotion = true);
    void updateInhibitorsForFocus(SurfaceId newKeyboardFocus);
    [[nodiscard]] wl_client* surfaceClient(SurfaceId surfaceId) const noexcept;
    [[nodiscard]] wl_resource* surfaceResource(SurfaceId surfaceId) const noexcept;
    [[nodiscard]] RectI surfaceGlobalRect(SurfaceId surfaceId) const noexcept;
    /// The part of surfaceGlobalRect() that a crop leaves. See Scene::setCrop().
    [[nodiscard]] RectI shownSurfaceRect(SurfaceId surfaceId) const noexcept;

    // Bind handlers
    static void bindSeat(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void bindRelativePointerMgr(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void bindPointerConstraints(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void bindCursorShapeMgr(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void bindShortcutsInhibitMgr(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void bindVirtualKeyboardMgr(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void bindVirtualPointerMgr(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);

    // wl_seat / wl_pointer / wl_keyboard / wl_touch requests
    static void seatGetPointer(wl_client* client, wl_resource* resource, std::uint32_t id);
    static void seatGetKeyboard(wl_client* client, wl_resource* resource, std::uint32_t id);
    static void seatGetTouch(wl_client* client, wl_resource* resource, std::uint32_t id);
    static void seatRelease(wl_client* client, wl_resource* resource);
    static void pointerSetCursor(wl_client* client, wl_resource* resource, std::uint32_t serial,
                                 wl_resource* surfaceRes, std::int32_t hotspotX, std::int32_t hotspotY);
    static void pointerRelease(wl_client* client, wl_resource* resource);
    static void keyboardRelease(wl_client* client, wl_resource* resource);
    static void touchRelease(wl_client* client, wl_resource* resource);

    // Relative pointer requests
    static void relPtrMgrDestroy(wl_client* client, wl_resource* resource);
    static void relPtrMgrGetRelPtr(wl_client* client, wl_resource* resource, std::uint32_t id, wl_resource* pointerRes);
    static void relPtrDestroy(wl_client* client, wl_resource* resource);

    // Pointer constraints requests
    static void constraintsDestroy(wl_client* client, wl_resource* resource);
    static void constraintsLockPointer(wl_client* client, wl_resource* resource, std::uint32_t id,
                                       wl_resource* surfaceRes, wl_resource* pointerRes, wl_resource* regionRes,
                                       std::uint32_t lifetime);
    static void constraintsConfinePointer(wl_client* client, wl_resource* resource, std::uint32_t id,
                                          wl_resource* surfaceRes, wl_resource* pointerRes, wl_resource* regionRes,
                                          std::uint32_t lifetime);
    static void lockedPointerDestroy(wl_client* client, wl_resource* resource);
    static void lockedPointerSetCursorHint(wl_client* client, wl_resource* resource, wl_fixed_t sx, wl_fixed_t sy);
    static void lockedPointerSetRegion(wl_client* client, wl_resource* resource, wl_resource* regionRes);
    static void confinedPointerDestroy(wl_client* client, wl_resource* resource);
    static void confinedPointerSetRegion(wl_client* client, wl_resource* resource, wl_resource* regionRes);

    // Cursor shape requests
    static void cursorShapeMgrDestroy(wl_client* client, wl_resource* resource);
    static void cursorShapeMgrGetPointer(wl_client* client, wl_resource* resource, std::uint32_t id,
                                         wl_resource* pointerRes);
    static void cursorShapeMgrGetTabletTool(wl_client* client, wl_resource* resource, std::uint32_t id,
                                            wl_resource* toolRes);
    static void cursorShapeDeviceDestroy(wl_client* client, wl_resource* resource);
    static void cursorShapeDeviceSetShape(wl_client* client, wl_resource* resource, std::uint32_t serial,
                                          std::uint32_t shape);

    // Shortcuts inhibit requests
    static void inhibitMgrDestroy(wl_client* client, wl_resource* resource);
    static void inhibitMgrInhibit(wl_client* client, wl_resource* resource, std::uint32_t id, wl_resource* surfaceRes,
                                  wl_resource* seatRes);
    static void inhibitorDestroy(wl_client* client, wl_resource* resource);

    // Virtual keyboard requests
    static void vkbMgrCreate(wl_client* client, wl_resource* resource, wl_resource* seatRes, std::uint32_t id);
    static void vkbKeymap(wl_client* client, wl_resource* resource, std::uint32_t format, std::int32_t fd,
                          std::uint32_t size);
    static void vkbKey(wl_client* client, wl_resource* resource, std::uint32_t time, std::uint32_t key,
                       std::uint32_t state);
    static void vkbModifiers(wl_client* client, wl_resource* resource, std::uint32_t depressed, std::uint32_t latched,
                             std::uint32_t locked, std::uint32_t group);
    static void vkbDestroy(wl_client* client, wl_resource* resource);

    // Virtual pointer requests
    static void vptrMgrCreate(wl_client* client, wl_resource* resource, wl_resource* seatRes, std::uint32_t id);
    static void vptrMgrCreateWithOutput(wl_client* client, wl_resource* resource, wl_resource* seatRes,
                                        wl_resource* outputRes, std::uint32_t id);
    static void vptrMgrDestroy(wl_client* client, wl_resource* resource);
    static void vptrMotion(wl_client* client, wl_resource* resource, std::uint32_t time, wl_fixed_t dx, wl_fixed_t dy);
    static void vptrMotionAbsolute(wl_client* client, wl_resource* resource, std::uint32_t time, std::uint32_t x,
                                   std::uint32_t y, std::uint32_t xExtent, std::uint32_t yExtent);
    static void vptrButton(wl_client* client, wl_resource* resource, std::uint32_t time, std::uint32_t button,
                           std::uint32_t state);
    static void vptrAxis(wl_client* client, wl_resource* resource, std::uint32_t time, std::uint32_t axis,
                         wl_fixed_t value);
    static void vptrFrame(wl_client* client, wl_resource* resource);
    static void vptrAxisSource(wl_client* client, wl_resource* resource, std::uint32_t axisSource);
    static void vptrAxisStop(wl_client* client, wl_resource* resource, std::uint32_t time, std::uint32_t axis);
    static void vptrAxisDiscrete(wl_client* client, wl_resource* resource, std::uint32_t time, std::uint32_t axis,
                                 wl_fixed_t value, std::int32_t discrete);
    static void vptrDestroy(wl_client* client, wl_resource* resource);

    Compositor* m_compositor = nullptr;
    wl_global* m_seatGlobal = nullptr;
    wl_global* m_relPtrGlobal = nullptr;
    wl_global* m_constraintsGlobal = nullptr;
    wl_global* m_cursorShapeGlobal = nullptr;
    wl_global* m_shortcutsInhibitGlobal = nullptr;
    wl_global* m_virtualKeyboardGlobal = nullptr;
    wl_global* m_virtualPointerGlobal = nullptr;

    std::unordered_map<wl_resource*, std::unique_ptr<SeatResourceBinding>> m_seatBindings;
    std::unordered_map<wl_resource*, std::unique_ptr<SeatResourceBinding>> m_pointerBindings;
    std::unordered_map<wl_resource*, std::unique_ptr<SeatResourceBinding>> m_keyboardBindings;
    XkbModifierWireState m_sentModifiers;
    std::unordered_map<wl_resource*, std::unique_ptr<SeatResourceBinding>> m_touchBindings;
    std::unordered_map<wl_resource*, std::unique_ptr<SeatResourceBinding>> m_relPtrBindings;
    std::unordered_map<wl_resource*, std::unique_ptr<CursorShapeDeviceBinding>> m_cursorShapeBindings;
    std::unordered_map<wl_resource*, std::unique_ptr<ConstraintBinding>> m_constraintBindings;
    std::unordered_map<wl_resource*, std::unique_ptr<InhibitorBinding>> m_inhibitorBindings;
    std::unordered_map<wl_resource*, std::unique_ptr<VirtualKeyboardBinding>> m_virtualKeyboardBindings;
    std::unordered_map<wl_resource*, std::unique_ptr<VirtualPointerBinding>> m_virtualPointerBindings;

    ConstraintBinding* m_activeConstraint = nullptr;
    bool m_pointerFrameDirty = false;
    bool m_hasTouchCapability = false;
    std::vector<wl_client*> m_touchDirtyClients;
    bool m_hasLastButtonPress = false;
    std::uint32_t m_lastButtonSerial = 0;
    wl_client* m_lastButtonClient = nullptr;
    SurfaceId m_lastButtonSurface;
    std::uint32_t m_lastButtonCode = 0;

    struct InputSerial
    {
        wl_client* client = nullptr;
        std::uint32_t serial = 0;
    };
    static constexpr std::size_t MaxInputSerials = 32;
    std::array<InputSerial, MaxInputSerials> m_inputSerials{};
    std::size_t m_inputSerialNext = 0;
    void dropInputSerialsOfOthers(const wl_client* client) noexcept;
    std::uint32_t m_keyboardEnterSerial = 0; ///< Of the surface that has the keyboard focus.

    static constexpr std::size_t MaxPointerFocusEnterSerials = 16;
    wl_client* m_pointerFocusSerialClient = nullptr;
    std::array<std::uint32_t, MaxPointerFocusEnterSerials> m_pointerFocusEnterSerials{};
    std::uint8_t m_pointerFocusEnterSerialCount = 0;
    std::uint8_t m_pointerFocusEnterSerialNext = 0;
};

} // namespace Phosphor
