// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>
#include <core/RectRegion.h>

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct xkb_context;
struct xkb_keymap;
struct xkb_state;

namespace Phosphor {

/// Window focus policy (workspace#6 Phase 4).
enum class FocusPolicy : std::uint8_t {
    Click = 0,
    FollowMouse = 1,
    Sloppy = 2,
};

/// Focus-stealing prevention policy for client activation requests. A request that does not get the focus marks the
/// window as urgent. The first request after a window maps needs no user action: clients ask for the focus
/// when they show a window, and the user started the program.
enum class FocusStealingPrevention : std::uint8_t {
    None = 0, ///< Every request gets the focus.
    Low = 1, ///< A request needs a token that comes from an input event of the user, as for all higher levels.
    Medium = 2, ///< The token also comes from the client of the active window, or the user gave no input for a second.
    High = 3, ///< The token also comes from the client of the active window.
    Extreme = 4, ///< No request gets the focus.
};

/// Focus and pointer interaction settings.
struct FocusConfig
{
    FocusPolicy policy = FocusPolicy::Click;
    bool raiseOnClick = true;
    bool raiseOnFocus = false;
    bool warpMouseToFocus = false;
    std::uint32_t focusFollowsMouseDelayMs = 0; ///< 0..2000 ms
    double focusFollowsMouseMaxScrollAmount = 0.0; ///< 0 disables scroll-gated FFM suppression
    bool middleClickPaste = true;
    FocusStealingPrevention focusStealingPrevention = FocusStealingPrevention::Low;

    [[nodiscard]] bool operator==(const FocusConfig&) const noexcept = default;
};

/// Hardware vs software cursor rendering policy.
enum class HardwareCursorPolicy : std::uint8_t {
    Auto = 0,
    ForceSoftware = 1,
};

/// Cursor theme, size, visibility, and findability settings.
struct CursorConfig
{
    std::string theme; ///< Empty uses XCURSOR_THEME env var, else built-in "Phosphor" default
    std::int32_t size = 24; ///< Clamped to [16, 96]
    bool sizeExplicit = false; ///< True when size was explicitly set rather than defaulting to XCURSOR_SIZE
    std::uint32_t hideAfterInactiveMs = 0; ///< 0 disables inactivity auto-hide
    bool hideWhenTyping = false;
    HardwareCursorPolicy hardwarePolicy = HardwareCursorPolicy::Auto;
    bool shakeToFind = false;

    [[nodiscard]] bool operator==(const CursorConfig&) const noexcept = default;
};

/// Canonical modifier bits used for compositor keybinds and shortcut matching.
enum ModifierMask : std::uint32_t {
    ModNone = 0,
    ModShift = 1u << 0,
    ModCtrl = 1u << 1,
    ModAlt = 1u << 2,
    ModSuper = 1u << 3,
};

/// Keyboard layout and repeat configuration.
struct KeyboardConfig
{
    std::string rules;
    std::string model;
    std::string layout = "us";
    std::string variant;
    std::string options;
    std::int32_t repeatRate = 25;
    std::int32_t repeatDelayMs = 600;
    bool numlockOnStartup = false;
    std::string layoutToggleShortcut; ///< XKB grp:* option (e.g. "grp:alt_shift_toggle")
    std::string composeKey; ///< XKB compose:* option (e.g. "compose:ralt")
    bool perWindowLayout = false;

    [[nodiscard]] bool operator==(const KeyboardConfig&) const noexcept = default;
};

/// Touchpad tap button mapping (libinput_config_tap_button_map).
enum class TapButtonMap : std::uint8_t {
    Lrm = 0, ///< 1/2/3 fingers -> Left/Right/Middle
    Lmr = 1, ///< 1/2/3 fingers -> Left/Middle/Right
};

/// Touchpad scroll method (libinput_config_scroll_method).
enum class ScrollMethod : std::uint8_t {
    TwoFinger = 0,
    Edge = 1,
    OnButtonDown = 2,
    None = 3,
};

/// Touchpad click method (libinput_config_click_method).
enum class ClickMethod : std::uint8_t {
    ButtonAreas = 0,
    Clickfinger = 1,
    None = 2,
};

/// Pointer/touchpad acceleration profile (libinput_config_accel_profile).
enum class AccelProfile : std::uint8_t {
    Adaptive = 0,
    Flat = 1,
};

/// Device send-events policy (libinput_config_send_events_mode).
enum class SendEventsMode : std::uint8_t {
    Enabled = 0,
    Disabled = 1,
    DisabledOnExternalMouse = 2,
};

/// Mouse configuration applied via libinput_device_config_*.
struct MouseConfig
{
    double accelSpeed = 0.0; ///< Clamped to [-1.0, 1.0]
    AccelProfile accelProfile = AccelProfile::Adaptive;
    bool naturalScroll = false;
    bool leftHanded = false;
    bool middleEmulation = false;
    double scrollFactor = 1.0; ///< Clamped to [0.1, 10.0]
    ScrollMethod scrollMethod = ScrollMethod::None;
    std::uint32_t scrollButton = 0; ///< Linux BTN_* code (0 = default)
    bool scrollButtonLock = false;

    [[nodiscard]] bool operator==(const MouseConfig&) const noexcept = default;
};

/// Touchpad configuration applied via libinput_device_config_* (workspace#6 Phase 9).
struct TouchpadConfig
{
    bool tapToClick = true;
    bool tapAndDrag = true;
    bool tapDragLock = false;
    TapButtonMap tapButtonMap = TapButtonMap::Lrm;
    bool naturalScroll = false;
    bool disableWhileTyping = true;
    bool leftHanded = false;
    bool middleEmulation = false;
    ScrollMethod scrollMethod = ScrollMethod::TwoFinger;
    ClickMethod clickMethod = ClickMethod::ButtonAreas;
    AccelProfile accelProfile = AccelProfile::Adaptive;
    double accelSpeed = 0.0; ///< Clamped to [-1.0, 1.0]
    double scrollFactor = 1.0; ///< Clamped to [0.1, 10.0]
    SendEventsMode sendEventsMode = SendEventsMode::Enabled;

    [[nodiscard]] bool operator==(const TouchpadConfig&) const noexcept = default;
};

/// Trackpoint / pointing-stick configuration applied via libinput_device_config_*.
struct TrackpointConfig
{
    double accelSpeed = 0.0; ///< Clamped to [-1.0, 1.0]
    AccelProfile accelProfile = AccelProfile::Adaptive;
    bool naturalScroll = false;
    double scrollFactor = 1.0; ///< Clamped to [0.1, 10.0]
    std::uint32_t scrollButton = 274; ///< Linux BTN_* code, BTN_MIDDLE by default (0 = no button scrolls)
    bool scrollButtonLock = false;

    [[nodiscard]] bool operator==(const TrackpointConfig&) const noexcept = default;
};

/// Drawing tablet configuration (output binding, orientation, active region, pressure).
struct TabletConfig
{
    /// Target output name (empty maps across the combined enabled output bounding box).
    std::string outputName;
    bool leftHanded = false;
    /// Rotation in degrees (0, 90, 180, or 270) applied when hasCalibrationMatrix is false.
    std::int32_t rotationDegrees = 0;
    bool hasCalibrationMatrix = false;
    std::array<float, 6> calibrationMatrix{1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f};
    /// Normalized sub-region of the tablet active area in [0.0, 1.0].
    double regionX = 0.0;
    double regionY = 0.0;
    double regionW = 1.0;
    double regionH = 1.0;
    bool relativeMode = false;
    /// Stylus pressure range and curve exponent applied to normalized [0, 1] pressure.
    float pressureMin = 0.0f; ///< Clamped to [0.0, 0.95]
    float pressureMax = 1.0f; ///< Clamped to [pressureMin + 0.05, 1.0]
    float pressureGamma = 1.0f; ///< Clamped to [0.25, 4.0]

    [[nodiscard]] bool operator==(const TabletConfig&) const noexcept = default;
};

/// Touchscreen output mapping and calibration configuration.
struct TouchConfig
{
    std::string outputName;
    bool hasCalibrationMatrix = false;
    std::array<float, 6> calibrationMatrix{1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f};

    [[nodiscard]] bool operator==(const TouchConfig&) const noexcept = default;
};

/// Per-device input override matched by device name (substring/exact) and/or vendor:product ID.
struct InputDeviceOverride
{
    std::string matchName;
    std::optional<std::uint32_t> vendorId;
    std::optional<std::uint32_t> productId;

    std::optional<double> accelSpeed;
    std::optional<AccelProfile> accelProfile;
    std::optional<bool> naturalScroll;
    std::optional<bool> leftHanded;
    std::optional<bool> middleEmulation;
    std::optional<double> scrollFactor;
    std::optional<ScrollMethod> scrollMethod;
    std::optional<std::uint32_t> scrollButton; ///< 0 is as in MouseConfig and TrackpointConfig
    std::optional<bool> scrollButtonLock;
    std::optional<bool> tapToClick;
    std::optional<bool> disableWhileTyping;
    std::optional<SendEventsMode> sendEventsMode;
    std::optional<std::string> outputName;
    std::optional<std::array<float, 6>> calibrationMatrix;

    [[nodiscard]] bool operator==(const InputDeviceOverride&) const noexcept = default;
};

/// Aggregate libinput device configuration (global categories + per-device overrides).
struct InputDeviceConfigs
{
    MouseConfig mouse{};
    TouchpadConfig touchpad{};
    TrackpointConfig trackpoint{};
    TabletConfig tablet{};
    TouchConfig touch{};
    std::vector<InputDeviceOverride> overrides;

    [[nodiscard]] bool operator==(const InputDeviceConfigs&) const noexcept = default;
};

/// Runtime descriptor of one connected libinput device (for `input.devices` IPC).
struct InputDeviceInfo
{
    std::string sysname;
    std::string name;
    std::string type; ///< "mouse", "touchpad", "trackpoint", "keyboard", "tablet", "touch", "other"
    std::uint32_t vendorId = 0;
    std::uint32_t productId = 0;
    bool hasPointer = false;
    bool hasKeyboard = false;
    bool hasTouch = false;
    bool hasTablet = false;
    bool hasGesture = false;
};

/// Registered touch screen device metadata used for output mapping, calibration, and seat capability.
struct TouchDeviceInfo
{
    std::uint32_t id = 0;
    std::string sysname;
    std::string name;
    std::string udevOutputName; ///< Output name reported by libinput/udev, if any.
    std::uint32_t vendorId = 0;
    std::uint32_t productId = 0;
    bool isVirtual = false;

    [[nodiscard]] bool operator==(const TouchDeviceInfo&) const noexcept = default;
};

/// Touchpad 3-finger / 4-finger swipe gesture action.
enum class SwipeGestureAction : std::uint8_t {
    None = 0,
    WorkspaceSwitch = 1,
    Overview = 2,
    ScrollingPan = 3,
};

/// Touchpad gesture kind for custom compositor gesture bindings.
enum class GestureKind : std::uint8_t {
    Swipe = 0,
    Pinch = 1,
};

/// Touchpad gesture direction for custom compositor gesture bindings.
enum class GestureDirection : std::uint8_t {
    None = 0,
    Left = 1,
    Right = 2,
    Up = 3,
    Down = 4,
    In = 5,
    Out = 6,
};

/// Configurable compositor touchpad gesture binding (swipe or pinch -> action or command).
struct CompositorGestureBind
{
    std::string id;
    GestureKind kind = GestureKind::Swipe;
    std::uint32_t fingers = 3; ///< Valid range [2, 5]. Out-of-range bindings are dropped.
    GestureDirection direction = GestureDirection::None;
    std::string action; ///< Built-in compositor action (validated by isValidCompositorAction)
    std::vector<std::string> command;

    [[nodiscard]] bool operator==(const CompositorGestureBind&) const noexcept = default;
};

/// Screen hot-corner trigger action.
enum class HotCornerAction : std::uint8_t {
    None = 0,
    Overview = 1,
    WorkspaceNext = 2,
    WorkspacePrev = 3,
    Lock = 4,
    Close = 5,
};

/// Touchpad swipe, drag-and-drop edge switching, and screen hot-corner configuration.
struct GestureConfig
{
    SwipeGestureAction swipe3Horizontal = SwipeGestureAction::ScrollingPan;
    SwipeGestureAction swipe3Vertical = SwipeGestureAction::None;
    SwipeGestureAction swipe4Horizontal = SwipeGestureAction::WorkspaceSwitch;
    SwipeGestureAction swipe4Vertical = SwipeGestureAction::Overview;
    std::int32_t swipeDistancePx = 120; ///< Clamped to [40, 400]
    double pinchThreshold = 0.25; ///< Scale delta from 1.0 to trigger pinch in or out. Clamped to [0.05, 0.80].
    bool invertHorizontal = false;
    bool invertVertical = false;
    std::vector<CompositorGestureBind> bindings;

    bool dndEdgeWorkspaceSwitch = true;
    std::uint32_t dndEdgeDelayMs = 450; ///< Clamped to [100, 2000]

    HotCornerAction topLeft = HotCornerAction::None;
    HotCornerAction topRight = HotCornerAction::None;
    HotCornerAction bottomLeft = HotCornerAction::None;
    HotCornerAction bottomRight = HotCornerAction::None;
    HotCornerAction edgeTop = HotCornerAction::None;
    HotCornerAction edgeBottom = HotCornerAction::None;
    HotCornerAction edgeLeft = HotCornerAction::None;
    HotCornerAction edgeRight = HotCornerAction::None;
    std::uint32_t hotCornerDelayMs = 150; ///< Clamped to [0, 2000]
    std::uint32_t hotCornerCooldownMs = 0; ///< Clamped to [0, 5000]
    std::int32_t hotCornerBarrierPx = 8; ///< Clamped to [0, 64]

    [[nodiscard]] bool operator==(const GestureConfig&) const noexcept = default;
};

/// GPU selection and rendering compatibility toggles.
struct RenderCompatibilityConfig
{
    std::string primaryGpu; ///< Empty = automatic DRM device selection
    bool directScanout = true;
    bool explicitSync = true;
    bool vfrIdle = false;

    [[nodiscard]] bool operator==(const RenderCompatibilityConfig&) const noexcept = default;
};

/// Tablet tool capability bitmask matching zwp_tablet_tool_v2_capability.
enum TabletToolCapabilityMask : std::uint32_t {
    TabletCapNone = 0,
    TabletCapTilt = 1u << 0,
    TabletCapDistance = 1u << 1,
    TabletCapRotation = 1u << 2,
    TabletCapSlider = 1u << 3,
    TabletCapWheel = 1u << 4,
    TabletCapPressure = 1u << 5,
};

/// Descriptor for one connected drawing tablet device (zwp_tablet_v2).
struct TabletDeviceInfo
{
    std::uint32_t id = 0;
    std::string name;
    std::uint32_t vendorId = 0;
    std::uint32_t productId = 0;
    std::string path;
};

/// Descriptor for one tablet stylus/tool (zwp_tablet_tool_v2).
struct TabletToolInfo
{
    std::uint32_t id = 0;
    std::uint32_t type = 0x140; ///< zwp_tablet_tool_v2_type::pen
    std::uint64_t hardwareSerial = 0;
    std::uint64_t hardwareIdWacom = 0;
    std::uint32_t capabilities = TabletCapNone;
};

/// Descriptor for one mode group on a tablet pad (zwp_tablet_pad_group_v2).
struct TabletPadGroupInfo
{
    std::vector<std::uint32_t> buttons;
    std::uint32_t ringCount = 0;
    std::uint32_t stripCount = 0;
    std::uint32_t modeCount = 1;
    std::uint32_t activeMode = 0;
};

/// Descriptor for one connected tablet pad (zwp_tablet_pad_v2).
struct TabletPadInfo
{
    std::uint32_t id = 0;
    std::uint32_t tabletId = 0;
    std::string path;
    std::uint32_t buttonCount = 0;
    std::vector<TabletPadGroupInfo> groups;
};

/// Axis snapshot for one tablet tool input frame.
struct TabletToolAxisEvent
{
    std::uint32_t timeMs = 0;
    bool hasPosition = false;
    double normX = 0.0; ///< Normalized [0.0, 1.0] across tablet surface
    double normY = 0.0; ///< Normalized [0.0, 1.0] across tablet surface
    double dx = 0.0; ///< Relative delta when TabletConfig::relativeMode is true
    double dy = 0.0;
    bool hasPressure = false;
    double pressure = 0.0; ///< [0.0, 1.0]
    bool hasDistance = false;
    double distance = 0.0; ///< [0.0, 1.0]
    bool hasTilt = false;
    double tiltX = 0.0; ///< Degrees
    double tiltY = 0.0; ///< Degrees
    bool hasRotation = false;
    double rotation = 0.0; ///< Degrees
    bool hasSlider = false;
    double slider = 0.0; ///< [-1.0, 1.0]
    bool hasWheel = false;
    double wheelDegrees = 0.0;
    std::int32_t wheelClicks = 0;
};

/// Trigger source for a compositor binding (workspace#119 Tier 2).
enum class BindTriggerKind : std::uint8_t {
    Key = 0,
    MouseButton = 1,
    Wheel = 2,
    Switch = 3,
    ModifierTap = 4,
};

/// Pointer wheel direction for wheel bindings.
enum class WheelDirection : std::uint8_t {
    None = 0,
    Up = 1,
    Down = 2,
    Left = 3,
    Right = 4,
};

/// Hardware switch toggle event (libinput LIBINPUT_EVENT_SWITCH_TOGGLE).
enum class SwitchEventKind : std::uint8_t {
    None = 0,
    LidClose = 1,
    LidOpen = 2,
    TabletModeOn = 3,
    TabletModeOff = 4,
};

/// Bitmask flags controlling when and how a binding fires.
enum BindFlags : std::uint32_t {
    BindFlagNone = 0,
    BindFlagAllowWhenLocked = 1u << 0,
    BindFlagRepeat = 1u << 1,
    BindFlagOnRelease = 1u << 2,
    BindFlagInhibitBypass = 1u << 3,
};

/// The key above Tab in a bind ("Above_Tab"). Its keysym is different in each keyboard layout, and its place is not.
/// The value is not a keysym of any key.
inline constexpr std::uint32_t kKeysymAboveTab = 0x1fff0029u;
inline constexpr std::uint32_t kEvdevKeyAboveTab = 41;

/// One compositor keybind, mouse/wheel/switch bind, or registered global shortcut.
struct Keybind
{
    std::string id;
    BindTriggerKind trigger = BindTriggerKind::Key;
    std::uint32_t mods = ModNone;
    std::uint32_t keysym = 0; // xkb_keysym_t (lowercased for letters)
    std::uint32_t mouseButton = 0; // Linux BTN_* code when trigger == MouseButton
    WheelDirection wheelDirection = WheelDirection::None;
    SwitchEventKind switchEvent = SwitchEventKind::None;
    std::uint32_t flags = BindFlagNone;
    std::string submap; ///< Empty means default/global submap
    std::string action; ///< Built-in compositor action (alternative to command)
    std::vector<std::string> command;
    bool isShortcut = false;
    bool isDefault = false; ///< Comes with the compositor, so a key that the user chose goes first
};

/// XKB serialized modifier wire state for wl_keyboard.modifiers.
struct XkbModifierWireState
{
    std::uint32_t depressed = 0;
    std::uint32_t latched = 0;
    std::uint32_t locked = 0;
    std::uint32_t group = 0;

    [[nodiscard]] bool operator==(const XkbModifierWireState& other) const noexcept = default;
};

/// Owns an xkbcommon context/keymap/state and a sealed anonymous memfd for
/// zero-copy wl_keyboard.keymap delivery.
class XkbKeymapState
{
public:
    XkbKeymapState() = default;
    ~XkbKeymapState();

    XkbKeymapState(const XkbKeymapState&) = delete;
    XkbKeymapState& operator=(const XkbKeymapState&) = delete;

    /// Takes the default keymap of the system when there is no keymap for @p config.
    [[nodiscard]] bool init(const KeyboardConfig& config);
    /// Whether there is a keymap for @p config
    [[nodiscard]] static bool hasKeymapFor(const KeyboardConfig& config);
    [[nodiscard]] bool setKeymapFromString(std::string_view keymapText);
    void shutdown();

    /// @p onChanged runs when another layout is active, for each way of change, and after each new keymap.
    void setLayoutObserver(void* userData, void (*onChanged)(void* userData)) noexcept
    {
        m_layoutObserverData = userData;
        m_onLayoutChanged = onChanged;
    }

    [[nodiscard]] bool isValid() const noexcept
    {
        return m_keymap != nullptr && m_state != nullptr && m_keymapFd >= 0 && m_keymapSize > 0;
    }

    [[nodiscard]] int keymapFd() const noexcept
    {
        return m_keymapFd;
    }

    [[nodiscard]] std::uint32_t keymapSize() const noexcept
    {
        return m_keymapSize;
    }

    /// Update xkb_state on a Linux evdev keycode press/release.
    /// Returns true if the serialized modifier wire state changed.
    bool updateKey(std::uint32_t evdevKeycode, bool pressed) noexcept;

    /// Apply explicit modifier wire masks (e.g. from a virtual keyboard or host seat).
    /// Returns true if the serialized modifier wire state changed.
    bool updateMask(std::uint32_t depressed, std::uint32_t latched, std::uint32_t locked, std::uint32_t group) noexcept;

    /// Toggle the NumLock locked modifier bit. Returns true if the modifier wire state changed.
    bool setNumLock(bool enabled) noexcept;

    /// Switch the active XKB layout group (clamped to valid range). Returns true if state changed.
    bool setActiveGroup(std::uint32_t group) noexcept;

    [[nodiscard]] std::uint32_t layoutCount() const noexcept;
    [[nodiscard]] std::string layoutName(std::uint32_t group) const;

    [[nodiscard]] XkbModifierWireState wireState() const noexcept
    {
        return m_wireState;
    }

    /// Canonical ModifierMask (Shift | Ctrl | Alt | Super) currently active.
    [[nodiscard]] std::uint32_t activeModifiers() const noexcept;

    /// Base-level (unshifted) and current-state keysyms for @p evdevKeycode,
    /// case-folded for ASCII/Latin letters so Shift+A matches keysym 'a'.
    void lookupMatchKeysyms(std::uint32_t evdevKeycode, std::uint32_t& outBaseSym,
                            std::uint32_t& outStateSym) const noexcept;

    /// Resolve the current-state keysym and UTF-8 text for @p evdevKeycode into
    /// caller-supplied @p buf. Returns byte length written (excluding NUL).
    [[nodiscard]] std::size_t lookupKeyUtf8(std::uint32_t evdevKeycode, std::uint32_t& outKeysym, char* buf,
                                            std::size_t bufSize) const noexcept;

private:
    bool installKeymap(xkb_keymap* keymap);
    void refreshModifierIndices() noexcept;
    bool refreshWireState() noexcept;
    void notifyLayoutChanged() const;
    void closeKeymapFd() noexcept;

    xkb_context* m_context = nullptr;
    xkb_keymap* m_keymap = nullptr;
    xkb_state* m_state = nullptr;
    int m_keymapFd = -1;
    std::uint32_t m_keymapSize = 0;

    std::uint32_t m_shiftIdx = 0xFFFFFFFFu;
    std::uint32_t m_ctrlIdx = 0xFFFFFFFFu;
    std::uint32_t m_altIdx = 0xFFFFFFFFu;
    std::uint32_t m_superIdx = 0xFFFFFFFFu;
    std::uint32_t m_numLockIdx = 0xFFFFFFFFu;
    XkbModifierWireState m_wireState{};

    void* m_layoutObserverData = nullptr;
    void (*m_onLayoutChanged)(void* userData) = nullptr;
};

/// Active pointer cursor state (client surface or wp_cursor_shape_v1 shape).
struct PointerCursorState
{
    SurfaceId surface;
    std::int32_t hotspotX = 0;
    std::int32_t hotspotY = 0;
    std::uint32_t shape = 1; // wp_cursor_shape_device_v1::shape::default
    bool hasSurface = false;
    bool hidden = false;
};

/// Parse a human-readable key combination such as "Super+Return" or "Ctrl+Alt+t"
/// into canonical @p outMods and lowercased xkb_keysym_t @p outKeysym.
[[nodiscard]] bool parseKeyCombo(std::string_view spec, std::uint32_t& outMods, std::uint32_t& outKeysym) noexcept;

/// Parse a key, mouse button, pointer wheel, or hardware switch trigger string.
[[nodiscard]] bool parseBindTrigger(std::string_view spec, BindTriggerKind& outKind, std::uint32_t& outMods,
                                    std::uint32_t& outKeysym, std::uint32_t& outMouseButton, WheelDirection& outWheel,
                                    SwitchEventKind& outSwitch) noexcept;

[[nodiscard]] const char* bindTriggerKindName(BindTriggerKind kind) noexcept;
[[nodiscard]] const char* wheelDirectionName(WheelDirection dir) noexcept;
[[nodiscard]] const char* switchEventKindName(SwitchEventKind ev) noexcept;
[[nodiscard]] bool parseSwitchEventKind(std::string_view spec, SwitchEventKind& outEvent) noexcept;
[[nodiscard]] std::string formatMouseButtonName(std::uint32_t button);

/// True when @p action names a supported built-in compositor bind action.
[[nodiscard]] bool isValidCompositorAction(std::string_view action) noexcept;

/// True when @p submap is empty (global) or a valid printable ASCII submap name (1..64 bytes, not "reset"/"default").
[[nodiscard]] bool isValidSubmapName(std::string_view submap) noexcept;

/// Parse a focus policy string ("click", "follow-mouse", "sloppy").
[[nodiscard]] bool parseFocusPolicy(std::string_view spec, FocusPolicy& outPolicy) noexcept;

/// Parse and format focus-stealing prevention and hardware cursor policies.
[[nodiscard]] bool parseFocusStealingPrevention(std::string_view spec, FocusStealingPrevention& outValue) noexcept;
[[nodiscard]] const char* focusStealingPreventionName(FocusStealingPrevention value) noexcept;
[[nodiscard]] bool parseHardwareCursorPolicy(std::string_view spec, HardwareCursorPolicy& outValue) noexcept;
[[nodiscard]] const char* hardwareCursorPolicyName(HardwareCursorPolicy value) noexcept;

/// Parse and format touchpad/mouse enum config strings (case-insensitive).
[[nodiscard]] bool parseTapButtonMap(std::string_view spec, TapButtonMap& outValue) noexcept;
[[nodiscard]] const char* tapButtonMapName(TapButtonMap value) noexcept;
[[nodiscard]] bool parseScrollMethod(std::string_view spec, ScrollMethod& outValue) noexcept;
[[nodiscard]] const char* scrollMethodName(ScrollMethod value) noexcept;
[[nodiscard]] bool parseClickMethod(std::string_view spec, ClickMethod& outValue) noexcept;
[[nodiscard]] const char* clickMethodName(ClickMethod value) noexcept;
[[nodiscard]] bool parseAccelProfile(std::string_view spec, AccelProfile& outValue) noexcept;
[[nodiscard]] const char* accelProfileName(AccelProfile value) noexcept;
[[nodiscard]] bool parseSendEventsMode(std::string_view spec, SendEventsMode& outValue) noexcept;
[[nodiscard]] const char* sendEventsModeName(SendEventsMode value) noexcept;
[[nodiscard]] bool parseSwipeGestureAction(std::string_view spec, SwipeGestureAction& outValue) noexcept;
[[nodiscard]] const char* swipeGestureActionName(SwipeGestureAction value) noexcept;
[[nodiscard]] bool parseGestureSpec(std::string_view spec, GestureKind& outKind, std::uint32_t& outFingers,
                                    GestureDirection& outDirection) noexcept;
[[nodiscard]] std::string formatGestureSpec(GestureKind kind, std::uint32_t fingers, GestureDirection direction);
[[nodiscard]] bool parseHotCornerAction(std::string_view spec, HotCornerAction& outValue) noexcept;
[[nodiscard]] const char* hotCornerActionName(HotCornerAction value) noexcept;

/// Combine KeyboardConfig.options with layoutToggleShortcut and composeKey without duplicates.
[[nodiscard]] std::string buildEffectiveXkbOptions(const KeyboardConfig& config);

/// True when @p rule matches a device with @p deviceName, @p vendorId, and @p productId.
[[nodiscard]] bool matchInputDeviceOverride(const InputDeviceOverride& rule, std::string_view deviceName,
                                            std::uint32_t vendorId, std::uint32_t productId) noexcept;

/// The settings that count for a device of @p type (InputDeviceInfo::type): those of its category, and over them the
/// overrides that match it. A later override wins. A setting that the type does not have is empty.
[[nodiscard]] InputDeviceOverride inputDeviceSettings(const InputDeviceConfigs& configs, std::string_view type,
                                                      std::string_view deviceName, std::uint32_t vendorId,
                                                      std::uint32_t productId);

/// Zero-allocation resolved settings view for touch screen and drawing tablet hot paths.
/// Views point into the InputDeviceConfigs passed to resolveTouchTabletSettings().
struct ResolvedTouchTabletSettingsView
{
    std::string_view outputName;
    std::optional<std::array<float, 6>> calibrationMatrix;
    bool leftHanded = false;
};

/// Resolve effective outputName, calibrationMatrix, and leftHanded for a touch screen or drawing tablet
/// without heap allocation.
[[nodiscard]] ResolvedTouchTabletSettingsView
resolveTouchTabletSettings(const InputDeviceConfigs& configs, std::string_view type, std::string_view deviceName,
                           std::uint32_t vendorId, std::uint32_t productId) noexcept;

/// Apply TabletConfig pressure range and gamma curve to a normalized [0, 1] stylus pressure.
[[nodiscard]] float mapTabletPressure(const TabletConfig& config, float rawPressure) noexcept;

/// Compute the 2x3 row-major libinput calibration matrix for @p config.
[[nodiscard]] std::array<float, 6> computeTabletCalibrationMatrix(const TabletConfig& config) noexcept;

/// Map normalized tablet coordinates [0.0, 1.0] through @p config active region and
/// calibration into global logical coordinates inside @p targetBounds.
void mapTabletNormalizedToGlobal(const TabletConfig& config, double normX, double normY, const RectI& targetBounds,
                                 double& outGlobalX, double& outGlobalY) noexcept;

/// Map normalized touch screen coordinates [0.0, 1.0] through an optional 2x3 row-major
/// calibration matrix and the target output's wl_output_transform (0..7) into global
/// logical coordinates inside @p targetBounds.
void mapTouchNormalizedToGlobal(const std::optional<std::array<float, 6>>& calibrationMatrix, double normX,
                                double normY, std::int32_t outputTransform, const RectI& targetBounds,
                                double& outGlobalX, double& outGlobalY) noexcept;

/**
 * @brief Qt-free data-oriented seat input manager (workspace#6 Phase 4).
 *
 * Holds keyboard XKB state, pointer/keyboard focus, focus policy, registered
 * shortcuts and user command binds, pressed key/button tracking, and active
 * shortcut inhibitors. Zero steady-state heap allocations on key/pointer events.
 */
class InputManager
{
public:
    using ShortcutActivatedFn = void (*)(void* userData, std::string_view id);
    using CommandRunnerFn = void (*)(void* userData, const std::vector<std::string>& command);
    using ActionRunnerFn = void (*)(void* userData, std::string_view action);
    using SubmapChangedFn = void (*)(void* userData, std::string_view submap);

    InputManager();
    ~InputManager() = default;

    InputManager(const InputManager&) = delete;
    InputManager& operator=(const InputManager&) = delete;

    [[nodiscard]] bool init(const KeyboardConfig& config = {});
    void shutdown();

    [[nodiscard]] bool setKeyboardConfig(const KeyboardConfig& config);
    void setKeyboardRepeat(std::int32_t rate, std::int32_t delayMs) noexcept;
    /// Changes the options that do not change the keymap. The active layout and the locks stay.
    void setKeyboardOptions(bool numlockOnStartup, bool perWindowLayout) noexcept;
    [[nodiscard]] const KeyboardConfig& keyboardConfig() const noexcept
    {
        return m_keyboardConfig;
    }

    void setTouchpadConfig(const TouchpadConfig& config) noexcept;
    [[nodiscard]] const TouchpadConfig& touchpadConfig() const noexcept
    {
        return m_deviceConfigs.touchpad;
    }

    void setTabletConfig(const TabletConfig& config);
    [[nodiscard]] const TabletConfig& tabletConfig() const noexcept
    {
        return m_deviceConfigs.tablet;
    }

    void setInputDeviceConfigs(const InputDeviceConfigs& configs);
    [[nodiscard]] const InputDeviceConfigs& inputDeviceConfigs() const noexcept
    {
        return m_deviceConfigs;
    }

    void setFocusConfig(const FocusConfig& config) noexcept;
    [[nodiscard]] const FocusConfig& focusConfig() const noexcept
    {
        return m_focusConfig;
    }

    void setCursorConfig(const CursorConfig& config);
    [[nodiscard]] const CursorConfig& cursorConfig() const noexcept
    {
        return m_cursorConfig;
    }

    void setGestureConfig(const GestureConfig& config);
    [[nodiscard]] const GestureConfig& gestureConfig() const noexcept
    {
        return m_gestureConfig;
    }

    [[nodiscard]] XkbKeymapState& keymap() noexcept
    {
        return m_keymap;
    }

    [[nodiscard]] const XkbKeymapState& keymap() const noexcept
    {
        return m_keymap;
    }

    // ── Focus policy ─────────────────────────────────────────────────────
    void setFocusPolicy(FocusPolicy policy) noexcept
    {
        m_focusConfig.policy = policy;
    }

    [[nodiscard]] FocusPolicy focusPolicy() const noexcept
    {
        return m_focusConfig.policy;
    }

    void setRaiseOnClick(bool enabled) noexcept
    {
        m_focusConfig.raiseOnClick = enabled;
    }

    [[nodiscard]] bool raiseOnClick() const noexcept
    {
        return m_focusConfig.raiseOnClick;
    }

    void setRaiseOnFocus(bool enabled) noexcept
    {
        m_focusConfig.raiseOnFocus = enabled;
    }

    [[nodiscard]] bool raiseOnFocus() const noexcept
    {
        return m_focusConfig.raiseOnFocus;
    }

    // ── Pointer & keyboard focus state ───────────────────────────────────
    [[nodiscard]] double pointerX() const noexcept
    {
        return m_pointerX;
    }

    [[nodiscard]] double pointerY() const noexcept
    {
        return m_pointerY;
    }

    void setPointerPosition(double x, double y) noexcept
    {
        m_pointerX = x;
        m_pointerY = y;
    }

    [[nodiscard]] SurfaceId pointerFocus() const noexcept
    {
        return m_pointerFocus;
    }

    void setPointerFocus(SurfaceId surface) noexcept
    {
        m_pointerFocus = surface;
    }

    [[nodiscard]] SurfaceId keyboardFocus() const noexcept
    {
        return m_keyboardFocus;
    }

    void setKeyboardFocus(SurfaceId surface) noexcept
    {
        m_keyboardFocus = surface;
        if (surface.isValid()) {
            m_keyboardReturns.clear();
        }
    }

    /// The layer surfaces that had the keyboard before the one that has it now, the latest one last. Each took it from
    /// the one before. They get it back in that order. A new focus clears the list.
    [[nodiscard]] const std::vector<SurfaceId>& keyboardReturns() const noexcept
    {
        return m_keyboardReturns;
    }

    void setKeyboardReturns(std::vector<SurfaceId> surfaces) noexcept
    {
        m_keyboardReturns = std::move(surfaces);
    }

    [[nodiscard]] ViewId activeView() const noexcept
    {
        return m_activeView;
    }

    void setActiveView(ViewId view) noexcept
    {
        m_activeView = view;
    }

    [[nodiscard]] PointerCursorState& cursorState() noexcept
    {
        return m_cursorState;
    }

    [[nodiscard]] const PointerCursorState& cursorState() const noexcept
    {
        return m_cursorState;
    }

    [[nodiscard]] const std::vector<std::uint32_t>& pressedKeys() const noexcept
    {
        return m_pressedKeys;
    }

    [[nodiscard]] bool isKeySuppressed(std::uint32_t keycode) const noexcept;
    /// Mark @p keycode as suppressed until its matching physical release.
    void suppressKey(std::uint32_t keycode);

    /// True while the user holds @p button and a mouse bind took its press.
    [[nodiscard]] bool isButtonSuppressed(std::uint32_t button) const noexcept;

    [[nodiscard]] const std::vector<std::uint32_t>& pressedButtons() const noexcept
    {
        return m_pressedButtons;
    }

    static constexpr std::size_t MaxPressedKeys = 64;
    /// An unlock suppresses each key that the user holds.
    static constexpr std::size_t MaxSuppressedKeys = MaxPressedKeys;
    static constexpr std::size_t MaxPressedButtons = 16;

    /// Track pressed keycode. Returns true if state actually changed (deduplicates).
    bool trackKeyState(std::uint32_t keycode, bool pressed);
    /// Track pressed pointer button. Returns true if state actually changed.
    bool trackButtonState(std::uint32_t button, bool pressed);

    // ── Shortcuts & user command binds ───────────────────────────────────
    void setShortcutCallback(ShortcutActivatedFn fn, void* userData) noexcept
    {
        m_shortcutCb = fn;
        m_shortcutUserData = userData;
    }

    void setCommandRunner(CommandRunnerFn fn, void* userData) noexcept
    {
        m_commandRunner = fn;
        m_commandRunnerUserData = userData;
    }

    void setActionRunner(ActionRunnerFn fn, void* userData) noexcept
    {
        m_actionRunner = fn;
        m_actionRunnerUserData = userData;
    }

    void setSubmapChangedCallback(SubmapChangedFn fn, void* userData) noexcept
    {
        m_submapChangedCb = fn;
        m_submapChangedUserData = userData;
    }

    void setActiveSubmap(std::string submap);
    [[nodiscard]] const std::string& activeSubmap() const noexcept
    {
        return m_activeSubmap;
    }

    void registerShortcutBind(std::string id, std::uint32_t mods, std::uint32_t keysym);
    void unregisterShortcutBind(std::string_view id);
    void addUserCommandBind(std::string id, std::uint32_t mods, std::uint32_t keysym, std::vector<std::string> command);
    void addUserBind(Keybind entry);
    void clearUserCommandBinds();

    [[nodiscard]] const std::vector<Keybind>& binds() const noexcept
    {
        return m_binds;
    }

    /// True when any default-submap compositor keybind or internal shortcut uses (@p mods, @p keysym).
    [[nodiscard]] bool hasCompositorKeyBind(std::uint32_t mods, std::uint32_t keysym) const noexcept;

    /// Check whether @p evdevKeycode (press or release) is intercepted by a
    /// compositor shortcut or user bind. Bypassed when @p shortcutsInhibited is true
    /// (unless BindFlagInhibitBypass is set) or when @p sessionLocked is true
    /// (unless BindFlagAllowWhenLocked is set).
    [[nodiscard]] bool interceptKey(std::uint32_t evdevKeycode, bool pressed, bool shortcutsInhibited,
                                    bool sessionLocked = false, std::uint64_t nowNs = 0);

    /// Check whether a pointer button press/release is intercepted by a mouse bind.
    [[nodiscard]] bool interceptPointerButton(std::uint32_t button, bool pressed, bool shortcutsInhibited,
                                              bool sessionLocked = false);

    /// Check whether a pointer wheel step is intercepted by a wheel bind.
    [[nodiscard]] bool interceptPointerWheel(WheelDirection direction, bool shortcutsInhibited,
                                             bool sessionLocked = false);

    /// Dispatch a hardware switch toggle event (lid / tablet mode) to matching binds.
    [[nodiscard]] bool dispatchSwitchEvent(SwitchEventKind ev, bool sessionLocked = false);

    /// Advance held keybind repeat timer for BindFlagRepeat binds.
    void advanceKeybindRepeat(std::uint64_t nowNs, bool sessionLocked, bool shortcutsInhibited = false);
    void clearKeybindRepeat() noexcept;
    /// Runs @p action again and again while the key at @p evdevKeycode and the current modifiers stay down.
    void armKeybindRepeat(std::uint32_t evdevKeycode, std::string action, std::uint64_t nowNs);
    /// The action that the key at @p evdevKeycode has with the current modifiers. Empty without one.
    [[nodiscard]] std::string boundKeyAction(std::uint32_t evdevKeycode) const;
    /// Clear active keybind repeat if the current modifier mask no longer matches the repeating bind.
    void syncKeybindRepeatModifiers() noexcept;
    /// Cancel all pending on-release binds without disturbing key/button suppression state.
    void clearPendingReleaseBinds() noexcept;
    /// Cancel any in-flight lone modifier-tap bind (e.g. on pointer button, scroll, or gesture).
    void cancelPendingModifierTap() noexcept;
    /// Invoke a compositor action and/or command through the configured bind runners.
    void invokeBindPayload(const std::string& action, const std::vector<std::string>& command);
    [[nodiscard]] bool hasActiveKeybindRepeat() const noexcept
    {
        return m_repeatBind.active;
    }

    /// Spawn a detached child process for a user command bind (default runner).
    static bool spawnDetachedCommand(const std::vector<std::string>& command);
    /// Non-blockingly reap any finished child processes spawned by spawnDetachedCommand().
    static void reapSpawnedChildren() noexcept;

private:
    struct PendingReleaseBind
    {
        std::uint32_t code = 0; ///< evdev keycode or mouse button
        std::string action;
        std::vector<std::string> command;
        bool allowWhenLocked = false;
    };

    struct ActiveRepeatBind
    {
        bool active = false;
        std::uint32_t keycode = 0;
        std::uint32_t mods = ModNone;
        std::uint64_t nextFireNs = 0;
        bool allowWhenLocked = false;
        bool inhibitBypass = false;
        std::string action;
        std::vector<std::string> command;
    };

    struct PendingModifierTap
    {
        bool active = false;
        bool cancelled = false;
        std::uint32_t keycode = 0;
        bool allowWhenLocked = false;
        bool inhibitBypass = false;
        std::string submap;
        std::string action;
        std::vector<std::string> command;
    };

    void fireBindPayload(const std::string& action, const std::vector<std::string>& command);

    KeyboardConfig m_keyboardConfig;
    InputDeviceConfigs m_deviceConfigs;
    FocusConfig m_focusConfig;
    CursorConfig m_cursorConfig;
    GestureConfig m_gestureConfig;
    XkbKeymapState m_keymap;

    double m_pointerX = 0.0;
    double m_pointerY = 0.0;
    SurfaceId m_pointerFocus;
    SurfaceId m_keyboardFocus;
    std::vector<SurfaceId> m_keyboardReturns; ///< See keyboardReturns()
    ViewId m_activeView;
    PointerCursorState m_cursorState{};

    std::vector<std::uint32_t> m_pressedKeys;
    std::vector<std::uint32_t> m_suppressedKeys;
    std::vector<std::uint32_t> m_pressedButtons;
    std::vector<std::uint32_t> m_suppressedButtons;
    std::vector<PendingReleaseBind> m_pendingReleaseKeys;
    std::vector<PendingReleaseBind> m_pendingReleaseButtons;
    PendingModifierTap m_pendingModifierTap{};
    ActiveRepeatBind m_repeatBind{};
    std::string m_activeSubmap;
    /// The first match runs: the binds of the user, then the shortcuts of the engine, then the default binds.
    std::vector<Keybind> m_binds;
    void insertBind(Keybind entry);

    ShortcutActivatedFn m_shortcutCb = nullptr;
    void* m_shortcutUserData = nullptr;
    CommandRunnerFn m_commandRunner = nullptr;
    void* m_commandRunnerUserData = nullptr;
    ActionRunnerFn m_actionRunner = nullptr;
    void* m_actionRunnerUserData = nullptr;
    SubmapChangedFn m_submapChangedCb = nullptr;
    void* m_submapChangedUserData = nullptr;
};

} // namespace Phosphor
