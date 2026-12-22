// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>
#include <core/Input.h>
#include <core/RectRegion.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

struct wl_array;
struct wl_client;
struct wl_display;
struct wl_global;
struct wl_resource;

namespace Phosphor {

class Compositor;

/**
 * @brief Server implementation of Wayland text input and input method protocols:
 *   - zwp_text_input_manager_v3 / zwp_text_input_v3 (up to v2, unprivileged)
 *   - zwp_input_method_manager_v2 / zwp_input_method_v2 (v1, privileged)
 *   - zwp_input_popup_surface_v2 (v1)
 *   - zwp_input_method_keyboard_grab_v2 (v1)
 *
 * Relays double-buffered state between focused text-input clients and the single
 * active input method on the seat, manages input-popup placement in the overlay
 * layer, and forwards grabbed hardware keyboard events without looping keys
 * synthesized by a virtual keyboard.
 */
class TextInputMethodGlobal
{
public:
    TextInputMethodGlobal() = default;
    ~TextInputMethodGlobal();

    TextInputMethodGlobal(const TextInputMethodGlobal&) = delete;
    TextInputMethodGlobal& operator=(const TextInputMethodGlobal&) = delete;

    [[nodiscard]] bool init(Compositor* compositor, wl_display* display);
    void destroy();
    void clearBindings();

    /// Returns true if @p global is the privileged zwp_input_method_manager_v2 global.
    [[nodiscard]] bool isPrivilegedGlobal(const wl_global* global) const noexcept;

    // ── Compositor & seat lifecycle hooks ────────────────────────────────
    void onKeyboardFocusChanged(SurfaceId oldFocus, SurfaceId newFocus);
    void onSurfaceCommitted(SurfaceId surfaceId);
    void onSurfaceMoved(SurfaceId surfaceId);
    void onSurfaceDestroyed(SurfaceId surfaceId);
    void onSessionLockChanged(bool locked);
    void broadcastKeymap();
    void broadcastRepeatInfo();

    // ── Input-method keyboard grab routing ───────────────────────────────
    [[nodiscard]] bool hasKeyboardGrab() const noexcept;
    [[nodiscard]] bool isKeyGrabbed(std::uint32_t evdevKeycode) const noexcept;
    [[nodiscard]] bool forwardKeyToGrab(std::uint32_t timeMs, std::uint32_t evdevKeycode, bool pressed);
    [[nodiscard]] bool forwardModifiersToGrab(const XkbModifierWireState& mods);

    // ── Introspection ────────────────────────────────────────────────────
    [[nodiscard]] bool hasActiveInputMethod() const noexcept;
    [[nodiscard]] bool isInputMethodActive() const noexcept;
    [[nodiscard]] bool isPopupActive(SurfaceId surfaceId) const noexcept;
    [[nodiscard]] SurfaceId activeTextInputSurface() const noexcept;
    [[nodiscard]] std::size_t popupCount() const noexcept;
    [[nodiscard]] bool isInputPanelRequested() const noexcept;
    [[nodiscard]] std::uint32_t activeContentHint() const noexcept;
    [[nodiscard]] const std::vector<std::uint32_t>& activeAvailableActions() const noexcept;
    [[nodiscard]] bool hasActiveCursorRect() const noexcept;
    [[nodiscard]] RectI activeCursorRect() const noexcept;

    // ── zwp_text_input_v3 v2 events ──────────────────────────────────────
    void sendActionToActiveTextInput(std::uint32_t action);
    void setInputLanguage(std::string_view bcp47Tag);
    void sendPreeditHintToActiveTextInput(std::uint32_t start, std::uint32_t end, std::uint32_t hint);

    static constexpr std::uint32_t TextInputVersion = 2;
    static constexpr std::uint32_t InputMethodVersion = 1;
    static constexpr std::size_t MaxUtf8TextBytes = 4000;

private:
    struct TextInputState
    {
        bool enabled = false;
        bool enableRequested = false;
        bool hasSurrounding = false;
        std::string surroundingText;
        std::int32_t surroundingCursor = 0;
        std::int32_t surroundingAnchor = 0;
        std::uint32_t changeCause = 0;
        bool hasChangeCause = false;
        std::uint32_t contentHint = 0;
        std::uint32_t contentPurpose = 0;
        bool hasContentType = false;
        bool hasCursorRect = false;
        RectI cursorRect;
        bool hasAvailableActions = false;
        std::vector<std::uint32_t> availableActions;
    };

    struct TextInputBinding
    {
        TextInputMethodGlobal* owner = nullptr;
        wl_client* client = nullptr;
        wl_resource* resource = nullptr;
        SurfaceId focusedSurface;
        std::uint32_t commitSerial = 0;
        bool inputPanelRequested = false;
        /// Two-stage cursor rectangle committed via zwp_text_input_v3.commit (v2+) and
        /// awaiting wl_surface.commit on focusedSurface before applying to current.cursorRect.
        bool hasCommittedCursorRect = false;
        RectI committedCursorRect;
        TextInputState pending;
        TextInputState current;
    };

    struct InputMethodPending
    {
        bool hasCommitString = false;
        std::string commitString;
        bool hasPreedit = false;
        std::string preeditText;
        std::int32_t preeditCursorBegin = 0;
        std::int32_t preeditCursorEnd = 0;
        bool hasDeleteSurrounding = false;
        std::uint32_t deleteBefore = 0;
        std::uint32_t deleteAfter = 0;
    };

    struct InputMethodBinding
    {
        TextInputMethodGlobal* owner = nullptr;
        wl_client* client = nullptr;
        wl_resource* resource = nullptr;
        bool inert = false;
        bool active = false;
        std::uint32_t doneSerial = 0;
        InputMethodPending pending;
    };

    struct PopupBinding
    {
        TextInputMethodGlobal* owner = nullptr;
        InputMethodBinding* im = nullptr;
        wl_resource* resource = nullptr;
        SurfaceId surface;
        bool hasLastSentRect = false;
        RectI lastSentRect;
    };

    struct KeyboardGrabBinding
    {
        TextInputMethodGlobal* owner = nullptr;
        InputMethodBinding* im = nullptr;
        wl_resource* resource = nullptr;
        bool inert = false;
    };

    // ── zwp_text_input_manager_v3 / zwp_text_input_v3 ────────────────────
    static void bindTextInputMgr(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void tiMgrDestroy(wl_client* client, wl_resource* resource);
    static void tiMgrGetTextInput(wl_client* client, wl_resource* resource, std::uint32_t id, wl_resource* seatRes);

    static void tiDestroy(wl_client* client, wl_resource* resource);
    static void tiEnable(wl_client* client, wl_resource* resource);
    static void tiDisable(wl_client* client, wl_resource* resource);
    static void tiSetSurroundingText(wl_client* client, wl_resource* resource, const char* text, std::int32_t cursor,
                                     std::int32_t anchor);
    static void tiSetTextChangeCause(wl_client* client, wl_resource* resource, std::uint32_t cause);
    static void tiSetContentType(wl_client* client, wl_resource* resource, std::uint32_t hint, std::uint32_t purpose);
    static void tiSetCursorRectangle(wl_client* client, wl_resource* resource, std::int32_t x, std::int32_t y,
                                     std::int32_t width, std::int32_t height);
    static void tiCommit(wl_client* client, wl_resource* resource);
    static void tiSetAvailableActions(wl_client* client, wl_resource* resource, wl_array* availableActions);
    static void tiShowInputPanel(wl_client* client, wl_resource* resource);
    static void tiHideInputPanel(wl_client* client, wl_resource* resource);

    // ── zwp_input_method_manager_v2 / zwp_input_method_v2 ────────────────
    static void bindInputMethodMgr(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void imMgrGetInputMethod(wl_client* client, wl_resource* resource, wl_resource* seatRes, std::uint32_t id);
    static void imMgrDestroy(wl_client* client, wl_resource* resource);

    static void imCommitString(wl_client* client, wl_resource* resource, const char* text);
    static void imSetPreeditString(wl_client* client, wl_resource* resource, const char* text, std::int32_t cursorBegin,
                                   std::int32_t cursorEnd);
    static void imDeleteSurroundingText(wl_client* client, wl_resource* resource, std::uint32_t beforeLength,
                                        std::uint32_t afterLength);
    static void imCommit(wl_client* client, wl_resource* resource, std::uint32_t serial);
    static void imGetInputPopupSurface(wl_client* client, wl_resource* resource, std::uint32_t id,
                                       wl_resource* surfaceRes);
    static void imGrabKeyboard(wl_client* client, wl_resource* resource, std::uint32_t keyboardId);
    static void imDestroy(wl_client* client, wl_resource* resource);

    static void popupDestroy(wl_client* client, wl_resource* resource);
    static void grabRelease(wl_client* client, wl_resource* resource);

    // ── Internal relay helpers ───────────────────────────────────────────
    void deactivateTextInput(TextInputBinding* ti, bool sendImDeactivate);
    void syncInputMethodFromTextInput(TextInputBinding& ti, bool sendActivate);
    void sendInputMethodDeactivate();
    void sendKeymapToGrab(wl_resource* grabRes);
    void sendRepeatInfoToGrab(wl_resource* grabRes);
    void sendModifiersToGrab(wl_resource* grabRes, const XkbModifierWireState& mods);
    void updatePopup(PopupBinding& popup);
    void updateAllPopups();
    void detachPopupSurface(PopupBinding& popup);

    Compositor* m_compositor = nullptr;
    wl_global* m_textInputMgrGlobal = nullptr;
    wl_global* m_inputMethodMgrGlobal = nullptr;

    std::unordered_map<wl_resource*, std::unique_ptr<TextInputBinding>> m_textInputs;
    std::unordered_map<wl_resource*, std::unique_ptr<InputMethodBinding>> m_inputMethods;
    std::unordered_map<wl_resource*, std::unique_ptr<PopupBinding>> m_popups;
    std::unordered_map<wl_resource*, std::unique_ptr<KeyboardGrabBinding>> m_keyboardGrabs;

    TextInputBinding* m_activeTextInput = nullptr;
    InputMethodBinding* m_activeInputMethod = nullptr;
    KeyboardGrabBinding* m_activeGrab = nullptr;
    std::vector<std::uint32_t> m_grabbedPressedKeys;
    std::string m_currentLanguage;
};

} // namespace Phosphor
