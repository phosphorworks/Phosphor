// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <backend/IBackend.h>
#include <core/AccessibilityState.h>
#include <core/BindActions.h>
#include <core/CommitQueue.h>
#include <core/CursorTheme.h>
#include <core/DamageRing.h>
#include <core/DecorationStyle.h>
#include <core/Effects.h>
#include <core/FrameArena.h>
#include <core/FramePlan.h>
#include <core/FrameScheduler.h>
#include <core/GlobalShortcuts.h>
#include <core/Handle.h>
#include <core/Input.h>
#include <core/LayoutTransaction.h>
#include <core/OutputChange.h>
#include <core/OutputConfigStore.h>
#include <core/OverviewLayout.h>
#include <core/PopupPlacement.h>
#include <core/RectRegion.h>
#include <core/Scene.h>
#include <core/SlotMap.h>
#include <core/SurfaceState.h>
#include <core/Visibility.h>
#include <core/WorkspaceConfig.h>
#include <wayland/Display.h>
#include <wayland/ExtBackgroundEffect.h>
#include <wayland/ExtIdle.h>
#include <wayland/ExtImageCopyCapture.h>
#include <wayland/ExtSessionLock.h>
#include <wayland/ExtWorkspace.h>
#include <wayland/ForeignToplevel.h>
#include <wayland/TextInputMethod.h>
#include <wayland/WpColorManagement.h>
#include <wayland/WpColorRepresentation.h>
#include <wayland/WpPointerWarp.h>
#include <wayland/WpTearingControl.h>
#include <wayland/WlAlphaModifier.h>
#include <wayland/WlCommitTiming.h>
#include <wayland/WlCompositor.h>
#include <wayland/WlContentType.h>
#include <wayland/WlDataDevice.h>
#include <wayland/WlDmabuf.h>
#include <wayland/WlFifo.h>
#include <wayland/WlFractionalScale.h>
#include <wayland/WlOutput.h>
#include <wayland/WlPointerGestures.h>
#include <wayland/WlPresentation.h>
#include <wayland/WlSeat.h>
#include <wayland/WlSecurityContext.h>
#include <wayland/WlShm.h>
#include <wayland/WlSinglePixelBuffer.h>
#include <wayland/WlSubcompositor.h>
#include <wayland/WlSyncObj.h>
#include <wayland/WlTabletV2.h>
#include <wayland/WlViewporter.h>
#include <wayland/WlrGammaControl.h>
#include <wayland/WlrLayerShell.h>
#include <wayland/WlrOutputManagement.h>
#include <wayland/WlrOutputPower.h>
#include <wayland/XdgActivation.h>
#include <wayland/XdgDecoration.h>
#include <wayland/XdgDialog.h>
#include <wayland/XdgForeign.h>
#include <wayland/XdgShell.h>
#include <wayland/XdgSessionManagement.h>
#include <wayland/XdgSystemBell.h>
#include <wayland/XdgToplevelIcon.h>
#include <wayland/XdgToplevelTag.h>
#include <wayland/XwaylandShell.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

struct wl_resource;

namespace Phosphor {

enum class SurfaceRole : std::uint8_t {
    None = 0,
    Subsurface = 1,
    XdgToplevel = 2,
    XdgPopup = 3,
    Cursor = 4,
    LayerSurface = 5,
    SessionLock = 6,
    DragIcon = 7,
    XwaylandSurface = 8,
    InputPopup = 9,
};

/// Hot per-surface data (POD + handles only; region vectors live in SurfaceCold).
struct SurfaceHot
{
    /// Container node holding contentNode and child subsurface containerNodes.
    NodeId containerNode;
    /// Renderable NodeKind::Surface child inside containerNode.
    NodeId contentNode;
    SubsurfaceId subsurface;
    XdgSurfaceId xdgSurface;
    LayerSurfaceId layerSurface;
    SessionLockSurfaceId lockSurface;
    ViewId xwaylandView;
    CommittedSurfaceHot committed;
    SurfaceRole role = SurfaceRole::None;
    bool xwaylandOverrideRedirect = false;
    /// Cursor role owner tag: 0 = unclaimed, 1 = wl_pointer, 0x80000000 | toolId = tablet tool.
    std::uint32_t cursorRoleOwner = 0;
};

struct SyncChildLock
{
    SurfaceId childSurface;
    CommitId commit;
};

struct SurfaceCold
{
    wl_resource* resource = nullptr;
    SurfaceStateSnapshot pending;
    CommittedSurfaceRegions committedRegions;
    /// Locked commits on direct child subsurfaces held until this parent surface commits.
    std::vector<SyncChildLock> syncChildLockedCommits;
    /// Presentation feedback handles latched on the currently committed content.
    std::vector<PresentationFeedbackId> latchedPresentationFeedbacks;
    /// wl_surface.get_release callbacks latched on the currently committed buffer.
    std::vector<FrameCallbackId> committedReleaseCallbacks;
};

struct SubsurfaceHot
{
    SurfaceId surface;
    SurfaceId parentSurface;
    std::int32_t x = 0;
    std::int32_t y = 0;
    bool synchronized = true;
};

struct SubsurfaceCold
{
    wl_resource* resource = nullptr;
};

struct BufferHot
{
    std::int32_t width = 0;
    std::int32_t height = 0;
    std::int32_t stride = 0;
    std::uint32_t shmFormat = 0;
    bool isShm = false;
    std::uint32_t busyCount = 0;
    std::uint32_t drmFormat = 0;
    std::uint64_t dmabufModifier = kDrmFormatModInvalid;
    std::uint32_t dmabufFlags = 0;
    bool isDmabuf = false;
    bool isSinglePixel = false;
    std::array<float, 4> singlePixelRgba{0.0f, 0.0f, 0.0f, 0.0f};
    bool dmabufImported = false;
    bool scanoutOnly = false;
    bool kmsImportedForScanout = false;
    bool clientDestroyed = false;
    std::uint32_t pendingAsyncReleases = 0;
    std::uint32_t directScanoutPins = 0;
};

struct BufferCold
{
    wl_resource* resource = nullptr;
    ClientDmabufDesc dmabuf;

    BufferCold() = default;
    explicit BufferCold(wl_resource* res) noexcept
        : resource(res)
    {
    }
    ~BufferCold()
    {
        dmabuf.closeFds();
    }
    BufferCold(const BufferCold&) = delete;
    BufferCold& operator=(const BufferCold&) = delete;
    BufferCold(BufferCold&& other) noexcept
        : resource(other.resource)
        , dmabuf(other.dmabuf)
    {
        other.resource = nullptr;
        for (std::uint32_t i = 0; i < 4; ++i) {
            other.dmabuf.planes[i].fd = -1;
        }
        other.dmabuf.planeCount = 0;
    }
    BufferCold& operator=(BufferCold&& other) noexcept
    {
        if (this != &other) {
            dmabuf.closeFds();
            resource = other.resource;
            dmabuf = other.dmabuf;
            other.resource = nullptr;
            for (std::uint32_t i = 0; i < 4; ++i) {
                other.dmabuf.planes[i].fd = -1;
            }
            other.dmabuf.planeCount = 0;
        }
        return *this;
    }
};

struct SyncTimelineHot
{
    std::uint32_t drmHandle = 0;
    std::uint32_t refCount = 1;
};

struct SyncTimelineCold
{
    wl_resource* resource = nullptr;
};

struct PresentationFeedbackHot
{
    SurfaceId surface;
};

struct PresentationFeedbackCold
{
    wl_resource* resource = nullptr;
};

struct FrameCallbackHot
{
    SurfaceId surface;
};

struct FrameCallbackCold
{
    wl_resource* resource = nullptr;
};

struct RegionHot
{
    std::uint32_t revision = 0;
};

struct RegionCold
{
    wl_resource* resource = nullptr;
    RectRegion region;
};

struct XdgPositionerCold
{
    wl_resource* resource = nullptr;
};

struct XdgSurfaceHot
{
    SurfaceId surface;
    XdgToplevelId toplevel;
    XdgPopupId popup;
    bool configured = false;
    bool initialConfigureSent = false;
    /// Null-buffer commits in the queue that have not been applied. A state request that comes after one of
    /// them is for the remap.
    std::uint32_t queuedResets = 0;
    std::uint32_t lastSentSerial = 0;
    std::uint32_t lastAckedSerial = 0;
    /// The geometry that set_window_geometry gave, applied by a commit. Once set, it stays set.
    std::optional<RectI> windowGeometry;
    /// The window geometry in effect, in surface-local coordinates: windowGeometry clamped to treeBounds, or
    /// treeBounds when the client set none. It is the frame of the window, and it moves the surface origin
    /// to its position negated. Each commit of a mapped surface sets it.
    RectI effectiveGeometry;
    /// The bounds of the surface and its mapped subsurfaces in surface-local coordinates, at the last commit.
    RectI treeBounds;
};

/// The configures of a surface that the client did not acknowledge yet.
class ConfigureSerials
{
public:
    /// A client that answers nothing must not fill the memory. Above this, the oldest serials leave their list.
    static constexpr std::size_t kLimit = 1024;

    enum class Answer {
        Current,
        Late, ///< The configure is from before the last unmap, so the answer has no effect.
        Unknown, ///< No configure had this serial, or the client answered it or a later one before.
    };

    void add(std::uint32_t serial)
    {
        m_current.serials.push_back(serial);
        m_current.limit();
    }

    /// Takes @p serial and the serials before it out of the list.
    [[nodiscard]] Answer acknowledge(std::uint32_t serial)
    {
        if (m_current.take(serial)) {
            m_late = {};
            return Answer::Current;
        }
        if (m_late.take(serial) || m_late.wasDropped(serial)) {
            return Answer::Late;
        }
        if (m_current.wasDropped(serial)) {
            m_late = {};
            return Answer::Current;
        }
        return Answer::Unknown;
    }

    /// The surface unmaps. The client can still answer the configures that were on their way then.
    void reset()
    {
        if (m_current.newestDropped) {
            // All the late serials are older than that one.
            m_late = {{}, m_current.newestDropped};
        }
        m_late.serials.insert(m_late.serials.end(), m_current.serials.begin(), m_current.serials.end());
        m_late.limit();
        m_current = {};
    }

    [[nodiscard]] std::size_t size() const noexcept
    {
        return m_current.serials.size() + m_late.serials.size();
    }

private:
    struct List
    {
        std::vector<std::uint32_t> serials;
        /// The client does not know that a serial left the list, so an answer to it or to an older one is no error.
        std::optional<std::uint32_t> newestDropped;

        void limit()
        {
            if (serials.size() > kLimit) {
                const auto kept = serials.end() - static_cast<std::ptrdiff_t>(kLimit);
                newestDropped = *std::prev(kept);
                serials.erase(serials.begin(), kept);
            }
        }

        bool take(std::uint32_t serial)
        {
            const auto it = std::ranges::find(serials, serial);
            if (it == serials.end()) {
                return false;
            }
            serials.erase(serials.begin(), std::next(it));
            newestDropped.reset();
            return true;
        }

        bool wasDropped(std::uint32_t serial) const
        {
            return newestDropped && static_cast<std::int32_t>(serial - *newestDropped) <= 0;
        }
    };

    List m_current;
    List m_late;
};

struct XdgSurfaceCold
{
    wl_resource* resource = nullptr;
    ConfigureSerials configureSerials;
};

struct XdgToplevelHot
{
    XdgSurfaceId xdgSurface;
    SurfaceId surface;
    ViewId view;
    XdgToplevelId parent;
    XdgToplevelId foreignParent;
    std::int32_t minWidth = 0;
    std::int32_t minHeight = 0;
    std::int32_t maxWidth = 0;
    std::int32_t maxHeight = 0;
    std::int32_t lastConfiguredWidth = 0;
    std::int32_t lastConfiguredHeight = 0;
    bool maximized = false;
    bool fullscreen = false;
    bool activated = false;
    bool resizing = false;
    bool lastConfiguredResizing = false;
    /// The tiled states (all four edges) were in the last configure.
    bool lastConfiguredTiled = false;
    bool isDialog = false;
    bool isModal = false;
    /// The dialog was modal when its role ended. A client ends the role just before it closes the window. The next
    /// commit that does not remove the content ends this state, because the window goes on without the role.
    bool wasModal = false;
    bool autoFloatedByDialog = false;
    /// True once wl_surface.commit has been called at least once after xdg_toplevel creation.
    bool committedAfterCreate = false;
};

struct XdgToplevelCold
{
    wl_resource* resource = nullptr;
    /// The output that set_fullscreen named before the initial configure, applied by that configure.
    OutputId requestedFullscreenOutput;
    /// State requests that came after a null-buffer commit that is still in the queue. The reset of that commit
    /// applies them after it discards the old state.
    std::optional<bool> maximizedAfterReset;
    std::optional<bool> fullscreenAfterReset;
    OutputId fullscreenOutputAfterReset;
    std::string title;
    std::string appId;
    std::string tag;
    std::string description;
    ToplevelIconData icon;
};

struct XdgPopupHot
{
    XdgSurfaceId xdgSurface;
    SurfaceId surface;
    XdgSurfaceId parentXdgSurface;
    LayerSurfaceId parentLayerSurface;
    XdgPositionerHot positioner; ///< The rules of now. The client can destroy its object at once.
    RectI geometry;
    RectI pendingGeometry;
    /// The configure that carries pendingGeometry. It has no value while no configure carried it yet.
    std::optional<std::uint32_t> pendingGeometrySerial;
    bool hasPendingGeometry = false;
    bool grabbed = false;
};

struct XdgPopupCold
{
    wl_resource* resource = nullptr;
    std::optional<std::uint32_t> repositionToken; ///< The next configure answers this reposition request.
};

/// Hot per-layer-surface state (zwlr_layer_surface_v1).
struct LayerSurfaceHot
{
    SurfaceId surface;
    OutputId output;
    std::uint32_t layer = 2;
    std::uint32_t anchor = 0;
    std::int32_t exclusiveZone = 0;
    std::uint32_t exclusiveEdge = 0;
    std::int32_t marginTop = 0;
    std::int32_t marginRight = 0;
    std::int32_t marginBottom = 0;
    std::int32_t marginLeft = 0;
    std::uint32_t desiredWidth = 0;
    std::uint32_t desiredHeight = 0;
    std::uint32_t keyboardInteractivity = 0;
    RectI geometry;
    std::uint32_t lastSentSerial = 0;
    std::uint32_t lastAckedSerial = 0;
    std::uint32_t lastSentWidth = 0;
    std::uint32_t lastSentHeight = 0;
    /// Null-buffer commits in the queue that have not been applied. The open configures are from before them.
    std::uint32_t queuedResets = 0;
    bool initialCommitted = false;
    bool initialConfigureSent = false;
    bool configured = false;
    bool closed = false;
    bool hiddenByFullscreen = false; ///< Top layer under a fullscreen view (syncTopLayerFullscreenVisibility())
};

struct LayerSurfaceCold
{
    wl_resource* resource = nullptr;
    std::string namespaceName;
    ConfigureSerials configureSerials;
};

/// Pending configure tuple for ext_session_lock_surface_v1 so dimensions match the acked serial.
struct SessionLockConfigure
{
    std::uint32_t serial = 0;
    std::int32_t width = 0;
    std::int32_t height = 0;
};

/// Hot per-session-lock-surface state (ext_session_lock_surface_v1).
struct SessionLockSurfaceHot
{
    SurfaceId surface;
    OutputId output;
    std::uint32_t lastSentSerial = 0;
    std::uint32_t lastAckedSerial = 0;
    std::int32_t configuredWidth = 0;
    std::int32_t configuredHeight = 0;
    bool configured = false;
    bool active = true;
};

struct SessionLockSurfaceCold
{
    wl_resource* resource = nullptr;
    std::vector<SessionLockConfigure> pendingConfigures;
};

/// Hot per-workspace state in the compositor's flat workspace table.
struct WorkspaceHot
{
    std::uint32_t number = 0; ///< 1-based place in the order of all workspaces
    OutputId output; ///< Owning output in PerOutput mode (invalid in GlobalSync)
    std::uint32_t index = 0; ///< 0-based place in the row of its output
    WorkspaceLayoutMode layoutMode = WorkspaceLayoutMode::Default;
    bool active = false;
    bool pinned = false; ///< Stays when it is empty, also without a name
    bool occupied = false; ///< Holds a window. updateWorkspaceOccupancy() brings it up to date.
};

struct WorkspaceCold
{
    std::string name; ///< The name that the user gave, or empty
    std::string uuid;
    std::string layoutScriptId; ///< Optional Luau script or tiling algorithm identifier
};

/// Screen-capture privacy redaction mode for private windows and tags (workspace#106).
enum class PrivacyRedactionMode : std::uint8_t {
    Blackout = 0, ///< Replace private regions with opaque black.
    Omit = 1, ///< Omit private views, popups, and portals from the capture pass so underlying content shows through.
    Blur = 2, ///< Apply a heavy multi-pass box blur over private regions in captured frames.
};

[[nodiscard]] std::string_view privacyRedactionModeName(PrivacyRedactionMode mode) noexcept;
[[nodiscard]] bool parsePrivacyRedactionMode(std::string_view name, PrivacyRedactionMode& outMode) noexcept;

/// Where the indicator of a tab group draws in the draw list of an output.
struct TabIndicatorPlace
{
    TabGroupId group;
    RectI bar;
    std::size_t index = 0; ///< The indicator draws just before the draw list entry with this index.
};

/// Zero-copy live picture-in-picture corner portal mirroring a source ViewId's GPU texture (workspace#106).
struct PortalMirror
{
    static constexpr std::int32_t kDefaultWidth = 384;
    static constexpr std::int32_t kDefaultHeight = 216;
    static constexpr std::int32_t kMinWidth = 160;
    static constexpr std::int32_t kMinHeight = 90;
    static constexpr std::int32_t kMaxWidth = 960;
    static constexpr std::int32_t kMaxHeight = 540;
    static constexpr std::int32_t kResizeHandlePx = 18;
    static constexpr std::size_t kMaxPortals = 16;

    std::uint64_t id = 0;
    ViewId sourceView;
    OutputId output;
    RectI geometry;
    float opacity = 0.96f;
    bool sticky = true;
};

/// Scope for a smart dropdown scratchpad binding (workspace#106).
enum class ScratchpadScope : std::uint8_t {
    Global = 0,
    Workspace = 1,
    Project = 2,
};

[[nodiscard]] std::string_view scratchpadScopeName(ScratchpadScope scope) noexcept;
[[nodiscard]] bool parseScratchpadScope(std::string_view name, ScratchpadScope& outScope) noexcept;

/// Named dropdown scratchpad binding (workspace#106).
struct ScratchpadEntry
{
    static constexpr std::size_t kMaxScratchpads = 32;
    static constexpr std::size_t kMaxNameLen = 64;
    static constexpr std::size_t kMaxProjectLen = 64;

    std::string name;
    ScratchpadScope scope = ScratchpadScope::Global;
    std::string projectName;
    WorkspaceId boundWorkspace;
    ViewId view;
    RectI savedGeometry;
    bool visible = false;
};

/// Pill rect in the overview tag drop dock (workspace#106).
struct OverviewTagPill
{
    std::string tag;
    RectI rect;
};

/// A window of a workspace as the overview shows it, in the coordinates of the screen.
struct OverviewWindow
{
    ViewId view;
    RectI frame; ///< A window of a strip has its place on the strip, also when the screen does not show it
    std::int32_t shiftX = 0; ///< From the place that the window has now to `frame`
    std::int32_t shiftY = 0;
    bool onStrip = false; ///< It moves with the strip
};

/// The place of one window on a strip. The engine puts a window that the screen does not show below all outputs, so
/// its geometry does not tell its place.
struct OverviewStripPlace
{
    ViewId view;
    std::int32_t x = 0;
    std::int32_t y = 0;
    /// The stack of its column is higher than the screen, which shows no part of this window.
    bool overflows = false;
    /// The part of the output that has the strip (empty = all of the output).
    RectI area{};
    std::uint32_t part = 0; ///< See StripId::part

    [[nodiscard]] bool operator==(const OverviewStripPlace&) const noexcept = default;
};

/// The strip of a workspace on an output.
struct OverviewStrip
{
    OutputId output;
    WorkspaceId workspace;
    std::vector<OverviewStripPlace> places;
    bool vertical = false;
    std::int32_t originX = 0; ///< Of the work area. setOverviewStrips() writes it
    std::int32_t originY = 0;

    [[nodiscard]] bool operator==(const OverviewStrip&) const = default;
};

/// A zone of a snapping workspace.
struct OverviewZone
{
    std::string id;
    std::string screen; ///< The part of the output that has the zone
    RectI frame;
    std::int32_t number = 0;
    bool occupied = false; ///< A window is in it

    [[nodiscard]] bool operator==(const OverviewZone&) const = default;
};

/// A snapping workspace on an output.
struct OverviewZones
{
    OutputId output;
    WorkspaceId workspace;
    std::vector<OverviewZone> zones;
    std::vector<ViewId> loose; ///< The windows in no zone. The overview shows each one as a card

    [[nodiscard]] bool operator==(const OverviewZones&) const = default;
};

/// A tab in the title of a window of the overview. The place is relative to the window, in the pixels of the picture.
struct OverviewTab
{
    OutputId output;
    ViewId window; ///< The tab that shows
    ViewId view;
    RectI place;

    [[nodiscard]] bool operator==(const OverviewTab&) const noexcept = default;
};

/// A scroll position that moves to its target.
struct OverviewScrollAxis
{
    double at = 0.0;
    double target = 0.0;

    [[nodiscard]] bool isMoving() const noexcept
    {
        return std::abs(at - target) >= 0.5;
    }
};

/// The scroll positions of the overview of one output, in logical pixels.
struct OverviewScroll
{
    OutputId output{};
    WorkspaceId workspace{}; ///< The workspace that `strip` is for
    OverviewScrollAxis column{}; ///< The column of the small workspaces
    OverviewScrollAxis strip{}; ///< From the part of the strip that the screen shows
    OverviewScrollAxis cards{}; ///< The row of the windows in no zone
};

/// The parts of the overview of one output in global logical coordinates. The compositor draws the windows of the
/// large workspace, and the interface draws the other parts in these places.
struct OverviewSections
{
    RectI projectChip; ///< The chip of the project session, in the same line as the tag pills
    std::vector<OverviewTagPill> pills;
    OverviewLayout layout;
    std::vector<WorkspaceId> workspaces;
    std::size_t selected = 0; ///< The large one in `workspaces`, or their number when there is none
    std::int32_t columnOffset = 0;
    std::vector<OverviewWindow> windows; ///< Of the large workspace, from the lowest one to the highest one
    std::vector<OverviewWindow> cards; ///< The windows of the large workspace in no zone, each one a card in `cardRow`
    OverviewCardRow cardRow;
    std::int32_t cardOffset = 0;
    std::vector<OverviewZone> zones; ///< Of the large workspace
    ViewId selectedView; ///< The window of `windows` or of `cards` that the user used last
    RectI content; ///< The work area with the whole strip, in the coordinates of the screen
    std::int32_t stripX = 0; ///< How far the user moved the strip
    std::int32_t stripY = 0;

    [[nodiscard]] RectI card(std::size_t index) const noexcept
    {
        return layout.cardRect(index, columnOffset);
    }
    [[nodiscard]] bool stripIsVertical() const noexcept
    {
        return content.height > layout.area.height;
    }
    [[nodiscard]] bool stripScrolls() const noexcept
    {
        return content != layout.area;
    }
    /// The frame of @p window in the part of the strip that the overview shows.
    [[nodiscard]] RectI shownFrame(const OverviewWindow& window) const noexcept
    {
        return window.onStrip ? window.frame.translated(-stripX, -stripY) : window.frame;
    }
};

/// The large workspace at the point @p progress of the zoom, from 0 to 1, on an output at @p screen. It names no
/// workspace.
[[nodiscard]] WorkspaceStreamTile overviewLargeTile(const RectI& screen, const OverviewLayout& layout,
                                                    float progress) noexcept;

/// How the picture of a window moves in the overview after the compositor put it on whole pixels.
struct OverviewMove
{
    std::int32_t scrollX = 0; ///< The scroll position of the strip, in logical pixels
    std::int32_t scrollY = 0;
    std::int32_t lowered = 0; ///< The most that the content goes down after that, in logical pixels
};

/// What shows a window.
enum class WindowPicture : std::uint8_t {
    Screen, ///< The frame of an output: the windows of its workspace, with their animations
    MovingDesktop, ///< The picture of a desktop that moves: the windows of any workspace, with their animations
    Overview, ///< The flat overview: the windows of any workspace, at rest and without a blur
};

/// What is below the pointer in the overview.
struct OverviewHit
{
    OutputId output;
    WorkspaceId workspace;
    ViewId view;
    ViewId tab; ///< The tab of `view` below the pointer
    std::string tag;
    bool isCard = false; ///< `workspace` is a small card, and not the large workspace
    bool isWindowCard = false; ///< `view` is a card below the large workspace
    int arrow = 0; ///< -1 or 1 for an arrow of the row of cards
    int zone = -1; ///< An index into the zones of the large workspace
    bool isZoneOccupied = false;

    /// The pointer is on a zone with no window, and no window covers it there.
    [[nodiscard]] bool hasEmptyZone() const noexcept
    {
        return zone >= 0 && !isZoneOccupied && !view.isValid();
    }
};

/// Active interactive drag-and-drop state inside workspace overview (workspace#106).
struct OverviewDragState
{
    static constexpr double kDragThresholdPx = 8.0;

    bool active = false;
    bool dragging = false;
    ViewId draggedView;
    WorkspaceId sourceWorkspace;
    WorkspaceId hoverWorkspace;
    ViewId hoverView;
    std::string hoverTag;
    OutputId hoverOutput;
    bool hoverIsCard = false; ///< `hoverWorkspace` is a small workspace
    int hoverZone = -1; ///< An index into the zones of `hoverOutput`, when the drop puts the window there
    bool startsOnCard = false; ///< The press is on a small workspace
    int arrow = 0; ///< The press is on an arrow of the row of cards
    ViewId tab; ///< The press is on this tab of the window
    OutputId output;
    double startX = 0.0;
    double startY = 0.0;
    double currentX = 0.0;
    double currentY = 0.0;
    std::uint32_t triggerButton = 0;
};

/// Active pointer move/resize grab state (zero heap allocations).
enum class InteractiveGrabKind : std::uint8_t {
    None = 0,
    Move = 1,
    Resize = 2,
    TabTearOff = 3,
    PortalMove = 4,
    PortalResize = 5,
};

/// One side of a window in a tab group. When the group ends, the window gets its place back, whatever size the client
/// drew in the group.
struct TabSize
{
    /// Size of the content and the strip of the tab indicator together, or 0 without a group. The group, the layout,
    /// the user or the client chose it. The decorations are not in it, so they can change.
    std::int32_t place = 0;
    std::int32_t content = 0; ///< Size that the client drew for this place, or 0 before its first one
    std::int32_t before = 0; ///< Size that the client had for the place before, or before the last request
    bool settled = false; ///< The client gave its answer to this place. The next other size is its own choice.
};

struct InteractiveGrabState
{
    InteractiveGrabKind kind = InteractiveGrabKind::None;
    ViewId view;
    TabGroupId tabGroup; ///< Owning tab group during TabTearOff
    ViewId tabDropTarget; ///< Highlighted drop target view during Move
    std::uint64_t portalId = 0; ///< Active PortalMirror id during PortalMove / PortalResize
    bool portalDragged = false; ///< True once PortalMove exceeds click threshold
    bool moved = false; ///< The user moved the view during Move. Without it, the grab is a click
    std::uint32_t edges = 0;
    std::uint32_t triggerButton = 0;
    double startPointerX = 0.0;
    double startPointerY = 0.0;
    RectI startGeometry;
    RectI startPlace; ///< Place of the view, without a maximized or fullscreen state. See Compositor::ownGeometry
    std::int32_t startTabLeft = 0; ///< What a tab indicator takes from startPlace at the left
    std::int32_t startTabTop = 0; ///< What a tab indicator takes from startPlace at the top
    TabSize startTabWidth; ///< Width of the view in its group, which a cancel brings back
    TabSize startTabHeight; ///< Height of the view in its group, which a cancel brings back
    RectI layoutArea; ///< Area that a layout gave the view in the move, in the state of the start
    bool startedInLayout = false; ///< A layout waited for the client at the start of the move
    bool gotLayout = false; ///< A layout gave the view a place during the move
    OutputId startOutput;
    bool startedMaximized = false;
    bool startedFullscreen = false;
    bool restarted = false; ///< A state ended during the resize, and startGeometry is the place after that state
    bool clientChooses = false; ///< The view had no place after that state, so its client chooses the size
    bool takesTile = false; ///< The view got a tile after that state, and the layout sets its geometry
    RectI lastRequestedGeometry;
    RectI pendingResizeGeometry;
    std::uint64_t inFlightResizeTxId = 0;
    std::uint64_t lastResizeTxFrame = 0;
    bool hasPendingResizeGeometry = false;
    bool handledByPlacement = false;
    bool isTouchGrab = false;
    std::int32_t touchId = -1;
    double currentTouchX = 0.0;
    double currentTouchY = 0.0;
};

/// Routing target of an active multi-touch contact point.
enum class TouchTargetKind : std::uint8_t {
    None = 0,
    ClientSurface = 1,
    Overview = 2,
    SsdButton = 3,
    SsdTitleBar = 4,
    SsdResize = 5,
};

/// DOD flat-table entry for one active touch screen contact.
struct ActiveTouchPoint
{
    std::int32_t id = -1;
    std::uint32_t deviceId = 0;
    SurfaceId surface;
    ViewId view;
    OutputId output;
    double globalX = 0.0;
    double globalY = 0.0;
    double localX = 0.0;
    double localY = 0.0;
    double startX = 0.0;
    double startY = 0.0;
    TouchTargetKind kind = TouchTargetKind::None;
    SsdButton ssdButton = SsdButton::None;
    std::uint32_t downSerial = 0;
    bool active = false;
};

/// Touch tap/selection state tracked while the workspace overview is open.
struct OverviewTouchState
{
    bool active = false;
    std::int32_t touchId = -1;
    ViewId view;
    ViewId tab;
    WorkspaceId workspace;
    OutputId output;
    std::string tag;
    bool startsOnCard = false;
    int arrow = 0;
};

/// Window size hints shared by X11 WM_NORMAL_HINTS and Wayland toplevel constraints.
struct ViewSizeHints
{
    std::int32_t minWidth = 0;
    std::int32_t minHeight = 0;
    std::int32_t maxWidth = 0;
    std::int32_t maxHeight = 0;
    std::int32_t baseWidth = 0;
    std::int32_t baseHeight = 0;
    std::int32_t widthInc = 0;
    std::int32_t heightInc = 0;
    std::int32_t minAspectNum = 0;
    std::int32_t minAspectDen = 0;
    std::int32_t maxAspectNum = 0;
    std::int32_t maxAspectDen = 0;
    bool fixedSize = false;

    bool operator==(const ViewSizeHints&) const = default;
};

/// Clamp @p target geometry to @p hints (min/max, base + resize increment, aspect ratio).
[[nodiscard]] RectI clampRectToSizeHints(const RectI& target, const ViewSizeHints& hints) noexcept;

/**
 * @brief Every input that changes how the server-side decoration of a view looks.
 *
 * syncViewDecorations() runs on each commit of a toplevel. It damages the
 * decoration bounds only when this key changes, so a commit that changes
 * nothing (for example the empty second commit of a FIFO swapchain) causes
 * no render.
 */
struct SsdDamageKey
{
    RectI bounds;
    std::uint64_t titlebarTextureId = 0;
    std::uint64_t frameTextureId = 0;
    std::uint64_t titlebarCacheRevision = 0;
    std::uint64_t themeRevision = 0;
    std::array<std::uint16_t, 4> radii{};
    std::int32_t borderWidth = 0;
    std::int32_t titleBarHeight = 0;
    bool active = false;
    bool tiled = false;
    bool maximized = false;
    bool urgent = false;
    bool shaded = false;
    bool shadow = false;

    [[nodiscard]] bool operator==(const SsdDamageKey&) const noexcept = default;
};

/// What syncViewInactiveDim() last damaged the view for (the dim overlay of an unfocused view).
struct InactiveDimKey
{
    RectI geometry;
    std::array<std::uint16_t, 4> radii{};
    float alpha = 0.0f;
    bool shown = false;

    [[nodiscard]] bool operator==(const InactiveDimKey&) const noexcept = default;
};

/// Stacking-order window entry in the compositor's flat view table.
struct ViewHot
{
    SurfaceId surface;
    XdgToplevelId toplevel;
    NodeId viewRootNode;
    NodeId ssdTitleBarNode;
    NodeId ssdTitleBarTexNode;
    NodeId ssdFrameTexNode;
    NodeId ssdDimOverlayNode;
    NodeId ssdBtnCloseNode;
    NodeId ssdBtnMaxNode;
    NodeId ssdBtnMinNode;
    NodeId blurNode;
    NodeId snapshotNode;
    OutputId output;
    /// The output that the view had before it became fullscreen on another one. Leaving fullscreen goes back to it.
    /// It is empty when the output did not change, or when the view was moved since.
    OutputId fullscreenHomeOutput;
    WorkspaceId workspace;
    TabGroupId tabGroup;
    /// The content fits the border of a tile, for a zone or a tile. See Compositor::setViewZoneFrame().
    bool hasZoneFrame = false;
    TabSize tabWidth;
    TabSize tabHeight;
    RectI geometry;
    RectI pendingGeometry;
    StripPlace strip; ///< Set it with Compositor::setStripPlace() once the view is mapped.
    RectI preMaximizedGeometry;
    RectI preFullscreenGeometry;
    RectI ssdBounds;
    SsdDamageKey ssdDamageKey; ///< What syncViewDecorations() last damaged ssdBounds for
    InactiveDimKey inactiveDimKey;
    WindowBorderRule borderRule; ///< See Compositor::setViewBorderRule()
    RectI iconGeometry; ///< Optional panel/taskbar icon rect for minimize/unminimize animations (iIconRect)
    ViewSizeHints sizeHints{};
    std::uint64_t lastTitleBarClickMs = 0;
    std::uint64_t titlebarTextureId = 0; ///< Cached external texture ID for rasterized design-language title bar
    std::uint64_t frameTextureId = 0; ///< Cached external texture ID for SVG 9-slice frame border + corner ornaments
    std::uint64_t titlebarCacheRevision = 1; ///< Bumped on title, icon, focus-fade, hover, or press changes
    std::uint64_t iconRevision = 0; ///< Bumped when xdg_toplevel_icon_v1 updates
    float focusFade = 0.0f; ///< Continuous focus factor 0..1 ramped over DecorationStyle::focusFadeMs
    float focusFadeStart = 0.0f;
    float focusFadeTarget = 0.0f;
    std::uint64_t focusFadeStartNs = 0;
    bool focusFadeActive = false;
    SsdButton hoveredSsdButton = SsdButton::None;
    SsdButton pressedSsdButton = SsdButton::None;
    std::int16_t hoveredTabIndex = -1; ///< Hovered tab index inside an integrated SSD titlebar tab strip
    bool hoveredTabClose = false; ///< True when pointer hovers the inline close button of hoveredTabIndex
    bool ssdButtonsVisible = false;
    bool mapped = false;
    bool serverDecorations = false;
    bool shaded = false;
    bool isXwayland = false;
    bool xwaylandMaximized = false;
    bool xwaylandFullscreen = false;
    bool floating = false;
    bool minimized = false;
    bool sticky = false;
    bool hasPinnedWorkspaces = false; ///< True when ViewCold::pinnedWorkspaces holds extra workspace memberships
    bool keepAbove = false;
    bool keepBelow = false;
    bool noBorder = false;
    bool clientNoBorder = false; ///< The client asked for a window without a border
    bool borderHiddenByRule = false; ///< A window rule or a command hides the border, whatever the client asks
    bool urgent = false;
    bool interactiveMoving = false;
    bool interactiveResizing = false;
    bool croppedLateClient = false;
    bool hasExplicitGeometry = false;
    bool keepPlacement = false;
    bool animationsExcluded = false;
    bool decorationsExcluded = false;
    bool privateInCapture = false; ///< Redact this view in screen captures (workspace#106)
    float opacity = 1.0f; ///< Per-view rule/appearance opacity in [0.0, 1.0]
    float scrollFactor = 1.0f; ///< Per-view pointer wheel/touchpad scroll multiplier in [0.05, 10.0]
    std::uint32_t xkbLayoutGroup = 0; ///< Remembered XKB layout group for per-window keyboard layout
    std::uint32_t cropExpectedSerial = 0;
    /// The 0x0 configure after which the size that the client chooses is fitted into the usable area.
    std::uint32_t fitAfterConfigureSerial = 0;
    /// The last configure that setViewGeometry() sent. Until its ack, the client commits frames of the old size.
    std::uint32_t geometryConfigureSerial = 0;
    /// Set fitAfterConfigureSerial from the next initial configure when it is 0x0: the view has no geometry of
    /// its own (a remap, or a state that ended before the initial configure).
    bool fitAtInitialConfigure = false;
    /// The client chooses the next size after a state, and the geometry can still be that of the state. A mapped view
    /// whose null buffer waits gets its 0x0 with the initial configure of the next map.
    [[nodiscard]] bool waitsForClientSize() const noexcept
    {
        return fitAfterConfigureSerial != 0 || (mapped && fitAtInitialConfigure);
    }
    /// The geometry is that of a tile or a zone: the view has one now, it had one and nothing moved it since, or it
    /// maps with the geometry of the tile from the last session.
    bool hasTileGeometry = false;
    /// The view floats only because it has no zone: the tiling of its screen ended, or the user dragged it out of a
    /// zone. The user did not ask for the float, so the view becomes a tile when tiling begins. The end of the float
    /// clears this.
    bool floatsWithoutChoice = false;
    /// The view has the stable ID of its next map already. See PlacementObserver::onViewOpening.
    bool hasStableIdForMap = false;
    /// The client restores its session, and the window had no zone and no tile there. It opens at that place.
    bool hasRestoredFreePlace = false;
    /// An X11 window that belongs to another one or that is no normal window, for example a dialog.
    bool isSecondaryXwayland = false;
    /// The view was moved to its output or workspace before it mapped, so the placement at map keeps that output.
    bool outputChosen = false;
    /// The geometry is that of maximized or fullscreen, not one of the view's own to go back to.
    bool geometryIsState = false;
    std::uint32_t resizeEdges = 0;
    std::uint64_t openSerial = 0; ///< Grows with each view: the order in which the views opened
    std::uint64_t tagMask = 0; ///< Bitmask of normalized multi-tag memberships (workspace#106)
    /// The time of the map, or 0 after the first focus or the first activation request.
    std::uint64_t mappedWithoutFocusNs = 0;
    /// When the view mapped last, in the count of Compositor::m_stackSerial. 0 when it is new for no window.
    std::uint64_t mapSerial = 0;
    std::uint64_t mapNs = 0; ///< The time of that map
    OutputId mapOutput; ///< Where the view opened, after the placement
    WorkspaceId mapWorkspace; ///< Where the view opened, after the placement
    /// When this fullscreen window covered all others last, in the same count. 0 for a window that is not fullscreen.
    std::uint64_t coverSerial = 0;
    OutputId coverOutput; ///< The output of that cover
    WorkspaceId coverWorkspace; ///< The workspace of that cover
};

struct ViewCold
{
    std::string stableId;
    std::string title;
    std::string appId;
    std::string windowTag; ///< Client-provided toplevel tag (xdg-toplevel-tag-v1)
    std::string windowDescription; ///< Client-provided translated toplevel description (xdg-toplevel-tag-v1)
    ViewId xwaylandParent; ///< See Compositor::setXwaylandViewSecondary()
    bool xwaylandIsModal = false; ///< See Compositor::setXwaylandViewModal()
    std::int32_t xwaylandProcessId = 0; ///< See Compositor::setXwaylandProcessId()
    std::uint32_t mapGeneration = 0; ///< Incremented on each map transition so remaps rotate stableId
    std::vector<WorkspaceId> pinnedWorkspaces; ///< Additional workspaces when a view is pinned to multiple workspaces
    std::vector<std::string> tags; ///< Sorted normalized multi-tag labels assigned to this view (workspace#106)
    struct ActivationRequest
    {
        SurfaceId sourceSurface;
        std::string appId;
        bool byUserAction = false;
    };
    static constexpr std::size_t MaxActivationsBeforeMap = 4;
    /// Clients can ask for the focus before the first buffer. The map judges the requests in their order.
    std::vector<ActivationRequest> activationsBeforeMap;
};

/// Hot per-tab-group state (Phase 12).
struct TabGroupHot
{
    ViewId activeView;
    WorkspaceId workspace;
    RectI geometry;
    std::uint32_t tabCount = 0;
    std::uint64_t indicatorTextureId = 0; ///< Cached external texture ID for chips-mode tab indicator
    std::uint64_t indicatorCacheRevision = 1; ///< Bumped on tab order, active tab, urgent state, or title changes
};

struct TabGroupCold
{
    std::vector<ViewId> views;
};

/// Plain function-pointer observer for effects IPC events (no QObject in core).
struct EffectsObserver
{
    void* userData = nullptr;
    void (*onOverviewChanged)(void* userData, bool active) = nullptr;
};

/// Plain function-pointer GPU snapshot hooks owned by Renderer (no QObject in core).
struct SnapshotHooks
{
    void* userData = nullptr;
    /// Capture a GPU snapshot of @p viewId's current surface texture and return an external texture ID (0 if none).
    std::uint64_t (*onCaptureViewSnapshot)(void* userData, ViewId viewId) = nullptr;
    /// Release a previously captured snapshot external texture ID.
    void (*onReleaseSnapshot)(void* userData, std::uint64_t snapshotId) = nullptr;
    /// Capture a full decorated or plain view snapshot (sync or deferred per @p flags).
    bool (*onCaptureViewComposite)(void* userData, ViewId viewId, SnapshotCaptureFlags flags,
                                   SnapshotCaptureResult* outResult) = nullptr;
    /// Whether an animation pack will draw a morph of @p viewId. Its snapshot then needs the decoration.
    bool (*packDrawsMorph)(void* userData, ViewId viewId, LayoutCrossfadeKind kind) = nullptr;
    /// Whether an animation pack will draw a switch to the tab @p viewId. Nothing else shows one.
    bool (*packDrawsTabSwitch)(void* userData, ViewId viewId) = nullptr;
};

/// Plain function-pointer observer for Qt/GPU boundaries (no QObject in core).
struct CompositorObserver
{
    void* userData = nullptr;
    void (*onOutputAdded)(void* userData, OutputId id, const OutputHot& hot, const OutputCold& cold) = nullptr;
    void (*onOutputUpdated)(void* userData, OutputId id, const OutputHot& hot, const OutputCold& cold) = nullptr;
    void (*onOutputRemoved)(void* userData, OutputId id) = nullptr;
    void (*onSurfaceDestroyed)(void* userData, SurfaceId id) = nullptr;
};

/// Plain function-pointer observer for session lifecycle boundaries (no QObject in core).
struct SessionObserver
{
    void* userData = nullptr;
    void (*onSessionLockedChanged)(void* userData, bool locked) = nullptr;
    /// The lock client is gone and did not unlock. The session stays locked until another lock client unlocks it.
    void (*onSessionLockClientLost)(void* userData) = nullptr;
};

/// Accepted system bell request metadata (xdg_system_bell_v1, workspace#188).
struct SystemBellEvent
{
    ViewId viewId;
    std::string windowId;
    std::string appId;
    std::string outputName;
    std::uint64_t timestampMs = 0;
};

/// Plain function-pointer observer for system bell notifications (no QObject in core).
struct SystemBellObserver
{
    void* userData = nullptr;
    void (*onSystemBell)(void* userData, const SystemBellEvent& event) = nullptr;
};

/// Plain function-pointer observer for the end of a session lock (no QObject in core).
struct SessionUnlockObserver
{
    void* userData = nullptr;
    /// The session is not locked any more. Also for a lock that ended before the outputs showed it, which
    /// SessionObserver does not tell.
    void (*onUnlocked)(void* userData) = nullptr;
};

/// Why the stored configuration of the set of monitors does not apply as it is.
enum class StoredOutputProblem : std::uint8_t {
    /// The monitor does not have the stored size. The output takes its preferred mode and the rest of the entry.
    ModeMissing,
    /// The hardware refused the configuration of the whole set. The outputs stay as they are.
    Refused,
    /// The changes of a display tool are in use, but neither the store nor the file has them. They end when the stored
    /// configuration applies again.
    NotSaved,
    /// The configuration of the host turns every connected monitor off. This one stays on.
    AllOff,
};

/// Plain function-pointer observer for the configuration of outputs (no QObject in core).
struct OutputConfigurationObserver
{
    void* userData = nullptr;
    /// Apply the configuration of the host to this output again. The hardware could not take it before, or the modes
    /// of the monitor changed.
    void (*onConfigurationDue)(void* userData, OutputId id) = nullptr;
    /// Replace the values of the stored @p entry that the host configures for this output, because they win.
    void (*onStoredEntry)(void* userData, OutputId id, StoredOutputEntry& entry) = nullptr;
    void (*onStoredProblem)(void* userData, std::string_view outputName, StoredOutputProblem problem) = nullptr;
};

/// What a key for a layout mode did.
enum class LayoutModeKeyResult : std::uint8_t {
    NotRunning, ///< Placement does not run, and the compositor changes the mode of the workspace.
    Unchanged,
    Changed,
    Refused, ///< The settings or a rule do not let the mode run here. The shell shows the reason, or the log has it.
    NotSaved, ///< The shell shows it, or the log has it.
};

/// Plain function-pointer observer for placement, workspace, and IPC boundaries (no QObject in core).
struct PlacementObserver
{
    void* userData = nullptr;
    void (*onOutputAdded)(void* userData, OutputId id, const OutputHot& hot, const OutputCold& cold) = nullptr;
    void (*onOutputUpdated)(void* userData, OutputId id, const OutputHot& hot, const OutputCold& cold) = nullptr;
    /// Fired before removeOutput() reassigns views or erases the output so observers can capture evacuees.
    void (*onOutputAboutToBeRemoved)(void* userData, OutputId id) = nullptr;
    void (*onOutputRemoved)(void* userData, OutputId id) = nullptr;
    void (*onOutputWorkAreaChanged)(void* userData, OutputId id, const OutputHot& hot,
                                    const OutputCold& cold) = nullptr;
    /// Fired before the first configure of a view that is in no state. The result is the content geometry that the
    /// view opens at, or empty when the client chooses its size. The view has the stable ID of its next map already.
    RectI (*onViewOpening)(void* userData, ViewId id) = nullptr;
    void (*onViewMapped)(void* userData, ViewId id) = nullptr;
    void (*onViewUnmapped)(void* userData, ViewId id) = nullptr;
    void (*onViewDestroyed)(void* userData, ViewId id) = nullptr;
    void (*onViewGeometryChanged)(void* userData, ViewId id, const RectI& geometry) = nullptr;
    /// An order for the output that the view is on ended a layout that waited for the client. The view stays there,
    /// also when its geometry is the same as before.
    void (*onLayoutEndedByOrder)(void* userData, ViewId id) = nullptr;
    /// Fired before an output or per-output workspace order moves @p id to @p targetOutput.
    void (*onViewOutputOrderAboutToRun)(void* userData, ViewId id, OutputId targetOutput, WorkspaceId targetWorkspace,
                                        bool movesWholeGroup) = nullptr;
    /// Fired after that output or per-output workspace order finishes.
    void (*onViewOutputOrderFinished)(void* userData, ViewId id, OutputId targetOutput, WorkspaceId targetWorkspace,
                                      bool movesWholeGroup, bool succeeded) = nullptr;
    /// Fired when a user, IPC call, or script explicitly chooses a view's geometry (noteChosenGeometry()).
    void (*onViewGeometryChosen)(void* userData, ViewId id) = nullptr;
    /// Fired before a view leaves any previous group and joins a tab group.
    void (*onViewJoinedTabGroup)(void* userData, ViewId id) = nullptr;
    void (*onViewFocusChanged)(void* userData, ViewId id) = nullptr;
    /// The user puts @p view in @p zone of @p workspace in the overview.
    void (*onOverviewZone)(void* userData, ViewId view, OutputId output, WorkspaceId workspace,
                           const OverviewZone& zone) = nullptr;
    /// The pointer went to another output while no view is active, so activeOutput() changed.
    void (*onActiveOutputChanged)(void* userData) = nullptr;
    void (*onViewMetadataChanged)(void* userData, ViewId id) = nullptr;
    void (*onViewStateChanged)(void* userData, ViewId id) = nullptr;
    /// The user asks for a float, or for its end, and the view has that state already. A float is one of the user from
    /// now on.
    void (*onViewFloatChosen)(void* userData, ViewId id, bool isFloating) = nullptr;
    /// Fired when the minimum a view tiles at can change: the client changes its size hints (an
    /// xdg_toplevel min or max size in a commit, or X11 WM_NORMAL_HINTS, also after an XWayland
    /// scale change converts them again), or a change of the decoration style, the decoration
    /// mode (setDecorationMode) or the view's server-side decoration (setViewServerDecorations)
    /// moves its tile insets.
    void (*onViewSizeHintsChanged)(void* userData, ViewId id) = nullptr;
    /// Returns true if the placement controller owns the view's geometry (tiled or scrolling).
    bool (*isViewManagedByPlacement)(void* userData, ViewId id) = nullptr;
    /// Returns the part of the screen that shows the view, or an empty rect when it shows wherever it is. A strip
    /// scrolls its columns over the edge of its screen.
    RectI (*viewCrop)(void* userData, ViewId id) = nullptr;
    /// Writes the present place of each column in the strip that the output shows. The layout keeps a column that is
    /// out of view below all outputs, and the frame of its window is there.
    void (*stripPlaces)(void* userData, OutputId output, std::vector<OverviewStripPlace>& out) = nullptr;
    /// Returns true if the placement controller takes ownership of the resize session.
    bool (*onViewMoveResizeStarted)(void* userData, ViewId id, bool isResize, std::uint32_t edges,
                                    const RectI& startGeometry) = nullptr;
    void (*onViewMoveResizeUpdated)(void* userData, ViewId id, bool isResize, std::uint32_t edges, double pointerX,
                                    double pointerY, std::int32_t dxTotal, std::int32_t dyTotal) = nullptr;
    void (*onViewMoveResizeFinished)(void* userData, ViewId id, bool isResize, bool cancelled) = nullptr;
    void (*onLayoutTransactionCompleted)(void* userData, std::uint64_t txId, bool timedOut) = nullptr;
    void (*onFrameFinished)(void* userData, std::uint64_t frameSequence) = nullptr;
    void (*onWorkspaceChanged)(void* userData, WorkspaceId activeWorkspace) = nullptr;
    void (*onWorkspacesUpdated)(void* userData) = nullptr;
    /// The session is locked, or not locked any more. The lock comes before all other events of it, and before the lock
    /// screen shows. The unlock comes after the windows show again.
    void (*onSessionLockedChanged)(void* userData, bool locked) = nullptr;
    /// The switch of the windows (windowSwitch()) starts, ends or selects a different window.
    void (*onWindowSwitchChanged)(void* userData) = nullptr;
    /// Whether the user has placement settings for the place of @p id in the row. An empty workspace with such
    /// settings stays while another one follows it, because its removal would delete them.
    bool (*workspaceHasSettings)(void* userData, WorkspaceId id) = nullptr;
    /// False when placement cannot save a mode that the user chose. The workspace then keeps its old mode.
    bool (*onWorkspaceLayoutModeChanged)(void* userData, WorkspaceId workspace, WorkspaceLayoutMode mode,
                                         std::string_view scriptId, bool chosen) = nullptr;
    /// A key chooses a layout mode on @p output, or the next one when @p mode is null.
    LayoutModeKeyResult (*onLayoutModeKey)(void* userData, WorkspaceId workspace, OutputId output,
                                           const WorkspaceLayoutMode* mode, std::string_view scriptId) = nullptr;
    /// False when the settings turn @p mode off. The next mode of a workspace passes over it.
    bool (*isLayoutModeEnabled)(void* userData, WorkspaceLayoutMode mode) = nullptr;
    /// False while a stored mode of @p workspace is not saved. The user can choose the same mode to save it.
    bool (*isWorkspaceLayoutModeSaved)(void* userData, WorkspaceId workspace) = nullptr;
    void (*onTabGroupsChanged)(void* userData) = nullptr;
    void (*onPortalsChanged)(void* userData) = nullptr;
    void (*onScratchpadsChanged)(void* userData) = nullptr;
    void (*onActivationRequested)(void* userData, ViewId id, std::string_view appId) = nullptr;
    /// Touchpad pointer gestures (workspace#130). Returning true claims the event
    /// so Compositor does not forward it to Wayland clients.
    bool (*onPointerSwipeBegin)(void* userData, std::uint32_t timeMs, std::uint32_t fingers) = nullptr;
    bool (*onPointerSwipeUpdate)(void* userData, std::uint32_t timeMs, double dx, double dy) = nullptr;
    bool (*onPointerSwipeEnd)(void* userData, std::uint32_t timeMs, bool cancelled) = nullptr;
    bool (*onPointerPinchBegin)(void* userData, std::uint32_t timeMs, std::uint32_t fingers) = nullptr;
    bool (*onPointerPinchUpdate)(void* userData, std::uint32_t timeMs, double dx, double dy, double scale,
                                 double rotation) = nullptr;
    bool (*onPointerPinchEnd)(void* userData, std::uint32_t timeMs, bool cancelled) = nullptr;
    bool (*onPointerHoldBegin)(void* userData, std::uint32_t timeMs, std::uint32_t fingers) = nullptr;
    bool (*onPointerHoldEnd)(void* userData, std::uint32_t timeMs, bool cancelled) = nullptr;
    /// Fired when Compositor cancels active input (session lock, releaseAllPressedInput, interactive grab).
    void (*onPointerGestureCancelled)(void* userData, std::uint32_t timeMs) = nullptr;
};

/// Plain function-pointer hooks for in-process overlay pointer and keyboard routing (no QObject in core).
struct OverlayInputHooks
{
    void* userData = nullptr;
    /// Returns true if an interactive in-process overlay handled pointer motion at (globalX, globalY).
    bool (*onPointerMotion)(void* userData, std::uint32_t timeMs, double globalX, double globalY) = nullptr;
    /// Called when the pointer leaves in-process overlays (e.g. session lock or grab start).
    void (*onPointerLeave)(void* userData) = nullptr;
    /// Returns true if an interactive in-process overlay consumed the pointer button event.
    bool (*onPointerButton)(void* userData, std::uint32_t timeMs, std::uint32_t button, bool pressed, double globalX,
                            double globalY) = nullptr;
    /// Returns true if an interactive in-process overlay consumed the pointer axis event.
    bool (*onPointerAxis)(void* userData, std::uint32_t timeMs, std::uint32_t axis, double value, double globalX,
                          double globalY) = nullptr;
    /// Returns true if an in-process overlay currently holds exclusive keyboard interactivity.
    bool (*hasExclusiveKeyboard)(void* userData) = nullptr;
    /// Returns true if an in-process overlay consumed the key event.
    bool (*onKey)(void* userData, std::uint32_t timeMs, std::uint32_t evdevKeycode, std::uint32_t keysym,
                  std::uint32_t mods, std::string_view utf8Text, bool pressed) = nullptr;
};

/// Plain function-pointer observer for pointer motion, warp, button, and output-removal events (no QObject in core).
struct PointerObserver
{
    void* userData = nullptr;
    void (*onPointerMotion)(void* userData, std::uint32_t timeMs, double globalX, double globalY) = nullptr;
    void (*onPointerWarp)(void* userData, double globalX, double globalY) = nullptr;
    void (*onPointerButton)(void* userData, std::uint32_t timeMs, std::uint32_t button, bool pressed, double globalX,
                            double globalY) = nullptr;
    void (*onOutputRemoved)(void* userData, OutputId outputId) = nullptr;
};

/// The choice of a window with a held key, as Alt+Tab does it. The list does not change while the user chooses, but a
/// window that closes leaves it.
struct WindowSwitch
{
    bool active = false;
    std::uint32_t heldMods = 0; ///< The switch ends when the user releases one of these modifiers
    OutputId output; ///< The output that shows the switcher
    std::vector<ViewId> views; ///< The last used window first
    /// A modal dialog that is in `views` at the place of the window that it blocks
    struct StandIn
    {
        ViewId window;
        ViewId dialog;
    };
    std::vector<StandIn> standIns;
    std::size_t current = 0;
};

/// Plain function-pointer bridge between Qt-free phosphor_core and phosphor_xwayland.
struct XwaylandHooks
{
    void* userData = nullptr;
    void (*onSurfaceSerialCommitted)(void* userData, SurfaceId surfaceId, std::uint64_t serial) = nullptr;
    void (*onSurfaceCommitted)(void* userData, SurfaceId surfaceId) = nullptr;
    void (*onSurfaceDestroyed)(void* userData, SurfaceId surfaceId) = nullptr;
    void (*onViewActivated)(void* userData, ViewId viewId, bool active) = nullptr;
    void (*onViewConfigure)(void* userData, ViewId viewId, const RectI& geometry, bool interactive) = nullptr;
    bool (*onBeginTransactionConfigure)(void* userData, ViewId viewId, const RectI& geometry, bool resizing,
                                        std::uint64_t* outSyncSerial) = nullptr;
    void (*onViewStateChanged)(void* userData, ViewId viewId, bool maximized, bool fullscreen,
                               bool minimized) = nullptr;
    void (*onViewClose)(void* userData, ViewId viewId) = nullptr;
    void (*onOutputsChanged)(void* userData) = nullptr;
    /// A layout entry of @p viewId ended before the client acked the _NET_WM_SYNC_REQUEST of
    /// @p syncSerial (a timeout, a cancel, an unmap). Unless a newer request waits, the client's
    /// own geometry counts again.
    void (*onEndTransactionConfigure)(void* userData, ViewId viewId, std::uint64_t syncSerial) = nullptr;
};

enum class CaptureDmabufResult : std::uint8_t {
    Ok = 0,
    BufferConstraints = 1,
    Failed = 2,
};

struct ImageCaptureDmabufRedaction
{
    bool fullBlackout = false;
    bool blur = false;
    const RectI* rects = nullptr;
    std::size_t rectCount = 0;
};

struct ImageCaptureHooks
{
    void* userData = nullptr;
    bool (*captureOutputRgba)(void* userData, OutputId outputId, bool paintCursors, std::uint8_t* dstRgba,
                              std::int32_t width, std::int32_t height, std::int32_t dstStride) = nullptr;
    bool (*captureViewRgba)(void* userData, ViewId viewId, std::uint8_t* dstRgba, std::int32_t width,
                            std::int32_t height, std::int32_t dstStride) = nullptr;
    bool (*captureCursorRgba)(void* userData, std::uint8_t* dstRgba, std::int32_t width, std::int32_t height,
                              std::int32_t dstStride) = nullptr;
    CaptureDmabufResult (*captureOutputDmabuf)(void* userData, OutputId outputId, bool paintCursors, BufferId dstBuffer,
                                               const ClientDmabufDesc& dstDesc,
                                               const ImageCaptureDmabufRedaction& redaction) = nullptr;
    CaptureDmabufResult (*captureViewDmabuf)(void* userData, ViewId viewId, BufferId dstBuffer,
                                             const ClientDmabufDesc& dstDesc,
                                             const ImageCaptureDmabufRedaction& redaction) = nullptr;
    CaptureDmabufResult (*captureCursorDmabuf)(void* userData, BufferId dstBuffer,
                                               const ClientDmabufDesc& dstDesc) = nullptr;
};

struct DisplayPolicyObserver
{
    void* userData = nullptr;
    void (*onDisplayPolicyChanged)(void* userData) = nullptr;
    /// The output went dark, or shows a picture again.
    void (*onOutputPowerChanged)(void* userData, OutputId id) = nullptr;
    /// Nobody confirmed the changes, and @p outputs have the state from before them again.
    void (*onOutputChangesReverted)(void* userData, std::span<const OutputId> outputs) = nullptr;
};

/// Which values of an output come from the configuration of the set of monitors.
struct KeptOutputValues
{
    OutputId output;
    bool hasVrr = false;
    bool hasHdr = false;
    bool hasSdrBrightness = false;
};

/// Why a mode stays in the list of an output.
enum class CustomModeProblem : std::uint8_t {
    NoSuchMode,
    ModeOfMonitor, ///< The monitor reports it.
    InUse,
};

/// What notifyUserActivity() tells about.
enum class UserActivity : std::uint8_t {
    Input, ///< The user started something, so a dark output that waits for input comes on.
    /// The end of an input, such as the release of a key, or a program that asks for activity. The user can have
    /// started it before the output went dark.
    Other,
};

/// A part of the state whose changes the IPC targets tell. Each part has one observer.
enum class StatePart : std::uint8_t {
    KeyboardLayout, ///< The active layout, or its name
    Input, ///< The keyboard layouts, the cursor theme and the settings of the focus
    InputDevices,
    Tags, ///< The known tags and the active ones
    WorkspaceSettings, ///< Also the private tags and the redaction mode. The end of a lock counts too.
    Effects, ///< EffectsConfig
    ActiveProject,
    StackingOrder,
    FullscreenOutputs, ///< The outputs that show a fullscreen window
};
inline constexpr std::size_t kStatePartCount = 9;

/// Plain function-pointer observer for one part of the state (no QObject in core). The part can be the same as before.
struct StateObserver
{
    void* userData = nullptr;
    void (*onChanged)(void* userData) = nullptr;
};

struct AccessibilityObserver
{
    void* userData = nullptr;
    void (*onAccessibilityChanged)(void* userData, const AccessibilityState& state) = nullptr;
};

/// Plain function-pointer hooks for Qt-boundary bind actions (lock, reload-config, quit). Each gives false when it
/// failed.
struct BindActionHooks
{
    void* userData = nullptr;
    bool (*onLock)(void* userData) = nullptr;
    bool (*onReloadConfig)(void* userData) = nullptr;
    bool (*onQuit)(void* userData) = nullptr;
};

/// Plain function-pointer observer for Qt-boundary Luau scripting plugins (no QObject in core).
struct ScriptingObserver
{
    void* userData = nullptr;
    void (*onOutputAdded)(void* userData, OutputId id) = nullptr;
    void (*onOutputRemoved)(void* userData, OutputId id, std::string_view name) = nullptr;
    void (*onViewMapped)(void* userData, ViewId id) = nullptr;
    void (*onViewUnmapped)(void* userData, ViewId id) = nullptr;
    void (*onViewDestroyed)(void* userData, ViewId id, bool wasMapped) = nullptr;
    void (*onViewFocusChanged)(void* userData, ViewId id) = nullptr;
    void (*onViewMetadataChanged)(void* userData, ViewId id) = nullptr;
    void (*onWorkspaceChanged)(void* userData, WorkspaceId activeWorkspace) = nullptr;
    void (*onOutputProfileChanged)(void* userData, OutputId id) = nullptr;
    void (*onTagChanged)(void* userData, OutputId output) = nullptr;
    void (*onTabGroupChanged)(void* userData) = nullptr;
    void (*onScratchpadChanged)(void* userData, std::string_view name, bool visible) = nullptr;
};

/**
 * @brief Data-oriented compositor core owning all entity slot maps, scene tree,
 *        commit queues, frame arena, Wayland display, protocols, and backend.
 *
 * Non-QObject core (workspace#32 rule 8). Runs systems in fixed order:
 *   applyCommits -> visibilityAndDamage -> buildOutputPlan -> execute(QRhi)
 *   -> commitOutputFrame -> finishFrame (frame callbacks + client flush + arena reset)
 */
class Compositor
{
public:
    Compositor();
    ~Compositor();

    Compositor(const Compositor&) = delete;
    Compositor& operator=(const Compositor&) = delete;

    void setObserver(const CompositorObserver& observer) noexcept
    {
        m_observer = observer;
    }

    void setSessionObserver(const SessionObserver& observer) noexcept
    {
        m_sessionObserver = observer;
    }

    void addSessionUnlockObserver(const SessionUnlockObserver& observer)
    {
        m_sessionUnlockObservers.push_back(observer);
    }
    /// Removes each observer with this user data.
    void removeSessionUnlockObserver(const void* userData)
    {
        std::erase_if(m_sessionUnlockObservers, [userData](const SessionUnlockObserver& observer) {
            return observer.userData == userData;
        });
    }

    void setOutputConfigurationObserver(const OutputConfigurationObserver& observer) noexcept
    {
        m_outputConfigurationObserver = observer;
    }

    /// Whether the hardware refused the last configuration of @p id by the host. Then onConfigurationDue comes when the
    /// session becomes active again.
    void setOutputConfigurationDue(OutputId id, bool due);
    /// The user gave @p id another configuration, so no refused one of before may replace it.
    void forgetDueOutputConfiguration(OutputId id);
    /// Apply each configuration that the hardware refused since the last call. The backend calls this when its session
    /// becomes active.
    void applyDueOutputConfigurations();

    /// The output that stays on although the configuration of the host turns every connected one off. An invalid one
    /// ends this. The host hears of a new one with StoredOutputProblem::AllOff when it is on, at the end of the change.
    void setOutputKeptOn(OutputId id);
    [[nodiscard]] OutputId outputKeptOn() const noexcept
    {
        return m_outputKeptOn;
    }

    /// Ask the host for the configuration of an output that is there already.
    void requestOutputConfiguration(OutputId id)
    {
        if (m_outputConfigurationObserver.onConfigurationDue) {
            m_outputConfigurationObserver.onConfigurationDue(m_outputConfigurationObserver.userData, id);
        }
    }

    void setSystemBellObserver(const SystemBellObserver& observer) noexcept
    {
        m_systemBellObserver = observer;
    }

    void setStateObserver(StatePart part, const StateObserver& observer) noexcept
    {
        m_stateObservers[static_cast<std::size_t>(part)] = observer;
    }
    void notifyStateChanged(StatePart part) const
    {
        if (const StateObserver& observer = m_stateObservers[static_cast<std::size_t>(part)]; observer.onChanged) {
            observer.onChanged(observer.userData);
        }
    }

    void setEffectsObserver(const EffectsObserver& observer) noexcept
    {
        m_effectsObserver = observer;
    }

    void setSnapshotHooks(const SnapshotHooks& hooks) noexcept
    {
        m_snapshotHooks = hooks;
    }

    void setMotionHooks(const MotionHooks& hooks) noexcept
    {
        m_motionHooks = hooks;
    }

    void setDisplayPolicyObserver(const DisplayPolicyObserver& observer) noexcept
    {
        m_displayPolicyObserver = observer;
    }

    void setImageCaptureHooks(const ImageCaptureHooks& hooks)
    {
        m_imageCaptureHooks = hooks;
        m_extImageCopyCapture.onCaptureHooksChanged();
    }

    [[nodiscard]] const ImageCaptureHooks& imageCaptureHooks() const noexcept
    {
        return m_imageCaptureHooks;
    }

    void setImageCaptureDmabufConfig(dev_t deviceId, std::vector<DrmFormatModifier> formats)
    {
        m_extImageCopyCapture.setDmabufConfig(deviceId, std::move(formats));
    }

    [[nodiscard]] dev_t imageCaptureDmabufDevice() const noexcept
    {
        return m_extImageCopyCapture.dmabufDevice();
    }

    [[nodiscard]] const std::vector<DrmFormatModifier>& imageCaptureDmabufFormats() const noexcept
    {
        return m_extImageCopyCapture.dmabufFormats();
    }

    [[nodiscard]] ExtImageCopyCaptureGlobal& imageCopyCapture() noexcept
    {
        return m_extImageCopyCapture;
    }

    [[nodiscard]] bool hasPendingImageCaptures() const noexcept
    {
        return m_extImageCopyCapture.hasPendingCaptures();
    }

    void fulfillPendingImageCaptures(std::uint64_t presentTimeNs)
    {
        m_extImageCopyCapture.fulfillPendingFrames(presentTimeNs);
    }

    [[nodiscard]] OutputId outputIdFromResource(wl_resource* outputRes) const noexcept
    {
        return m_outputManager.outputIdFromResource(outputRes);
    }

    [[nodiscard]] ViewId viewIdFromForeignToplevelHandle(wl_resource* handleRes) const noexcept
    {
        return m_foreignToplevel.viewIdFromExtHandle(handleRes);
    }

    [[nodiscard]] std::string_view foreignToplevelIdForView(ViewId id) const noexcept
    {
        return m_foreignToplevel.identifierForView(id);
    }

    [[nodiscard]] ViewId viewIdFromForeignIdentifier(std::string_view identifier) const noexcept
    {
        return m_foreignToplevel.viewIdFromIdentifier(identifier);
    }

    void setSurfacePendingTearingHint(SurfaceId surfaceId, TearingHint hint);
    void setSurfacePendingColorDescription(SurfaceId surfaceId, const ColorImageDescription& desc, RenderIntent intent);
    void clearSurfacePendingColorDescription(SurfaceId surfaceId);
    void setSurfacePendingColorRepresentation(SurfaceId surfaceId, const ColorRepresentationState& state);

    [[nodiscard]] const OutputHot* outputHot(OutputId id) const noexcept
    {
        return m_outputs.hot(id);
    }

    [[nodiscard]] OutputId preferredOutputForSurface(SurfaceId surfaceId) const noexcept;
    [[nodiscard]] ColorImageDescription preferredColorDescriptionForSurface(SurfaceId surfaceId) const noexcept;

    bool setOutputHdr(OutputId id, bool enabled);
    void syncBackendOutputHdr(OutputId id);
    /// The hardware refused the HDR of a frame of @p id, and the backend goes on in SDR. The output changes at the
    /// start of the next frame, because a renderer calls this in the middle of one.
    void onBackendHdrRefused(OutputId id);
    bool setOutputSdrBrightness(OutputId id, float nits);
    bool setOutputPrimary(OutputId id);
    [[nodiscard]] OutputId primaryOutput() const noexcept;
    /// The output that the user works on: that of the active window, else the one below the pointer, else the first
    /// one. Not valid only when there is no output.
    [[nodiscard]] OutputId activeOutput() const noexcept
    {
        return layoutModeOutput();
    }
    /// Sets the position of the pointer, and tells when activeOutput() changes with it.
    void putPointerAt(double globalX, double globalY);
    bool setOutputMirror(OutputId id, OutputId sourceOutput);
    /// Whether @p id mirrors an output and is at its position. A call of setOutputPosition() can move a mirror away and
    /// keep the link.
    [[nodiscard]] bool followsMirrorSource(OutputId id) const noexcept;
    bool setOutputVrrMode(OutputId id, std::optional<VrrMode> mode);
    bool setOutputDirectScanout(OutputId id, std::optional<bool> enabled);
    bool setOutputVfrOverride(OutputId id, std::optional<bool> enabled);
    [[nodiscard]] bool isIdleVfrAllowed() const noexcept;
    bool setOutputColorManagement(OutputId id, float hdrMinLuminanceNits, float hdrMaxLuminanceNits,
                                  bool nightLightEnabled);
    /// The preferred mode of the monitor, or the mode that the output has when no mode is preferred.
    [[nodiscard]] OutputModeInfo preferredOutputMode(OutputId id) const;
    /// The mode that a configuration of this size and rate gives an output: the one that the output shows for it, or
    /// the preferred mode when the monitor does not have the size.
    [[nodiscard]] OutputModeInfo outputModeFor(OutputId id, std::int32_t width, std::int32_t height,
                                               std::int32_t refreshMilliHz) const;
    /// The refresh rate that the output has when it gets a mode of this size and refresh rate.
    [[nodiscard]] std::int32_t outputRefreshFor(OutputId id, std::int32_t width, std::int32_t height,
                                                std::int32_t refreshMilliHz) const;
    /// Take a mode of addCustomOutputMode() from the list.
    std::expected<void, CustomModeProblem> removeCustomOutputMode(OutputId id, std::int32_t width, std::int32_t height,
                                                                  std::int32_t refreshMilliHz);
    bool addCustomOutputMode(OutputId id, std::int32_t width, std::int32_t height, std::int32_t refreshMilliHz);
    /// @p valueFor gives the value of each output. Without it, each output gets the global one.
    void setGlobalHdr(bool enabled, const std::function<bool(OutputId)>& valueFor = {});
    [[nodiscard]] bool globalHdrEnabled() const noexcept
    {
        return m_globalHdrEnabled;
    }
    void setGlobalSdrBrightness(float nits, const std::function<float(OutputId)>& valueFor = {});
    [[nodiscard]] float globalSdrBrightnessNits() const noexcept
    {
        return m_globalSdrBrightnessNits;
    }

    [[nodiscard]] bool tryStageOverlayPlane(OutputId outputId, const OverlayPlanePlan& plan);
    void clearStagedOverlayPlane(OutputId outputId);

    [[nodiscard]] WpColorManagementGlobal& colorManagement() noexcept
    {
        return m_wpColorManagement;
    }
    [[nodiscard]] WpColorRepresentationGlobal& colorRepresentation() noexcept
    {
        return m_wpColorRepresentation;
    }

    void setVrrMode(VrrMode mode);
    [[nodiscard]] VrrMode vrrMode() const noexcept
    {
        return m_vrrMode;
    }

    void setAllowTearing(bool allow);

    [[nodiscard]] bool allowTearing() const noexcept
    {
        return m_allowTearing;
    }

    /// Wake output scheduler(s) for pending screen capture without injecting synthetic output damage.
    void scheduleCaptureTick(OutputId onlyOutput = {}) noexcept;

    [[nodiscard]] bool isTearingControlPublished() const noexcept
    {
        return m_wpTearingControl.isPublished();
    }

    [[nodiscard]] bool resolveOutputAdaptiveSync(OutputId outputId) const noexcept;
    [[nodiscard]] bool shouldAllowAsyncFlip(OutputId outputId, SurfaceId directScanoutSurface = {}) const noexcept;
    void syncOutputsAdaptiveSync();

    void setAccessibilityObserver(const AccessibilityObserver& observer) noexcept
    {
        m_accessibilityObserver = observer;
    }

    void setScriptingObserver(const ScriptingObserver& observer) noexcept
    {
        m_scriptingObserver = observer;
    }

    void setBindActionHooks(const BindActionHooks& hooks) noexcept
    {
        m_bindActionHooks = hooks;
    }

    [[nodiscard]] const AccessibilityState& accessibilityState() const noexcept
    {
        return m_accessibility;
    }

    [[nodiscard]] bool hasAccessibilityPostPass() const noexcept
    {
        return m_accessibility.hasPostPass();
    }

    void setZoomFactor(float factor);
    void zoomIn();
    void zoomOut();
    void resetZoom();
    void setZoomStep(float step);
    void setZoomTrackingMode(ZoomTrackingMode mode);
    void setZoomCenter(float centerX, float centerY);
    void setZoomFollowPointer(bool follow);
    void setInvertColors(bool enabled);
    void setGrayscale(bool enabled);
    void setReducedMotion(bool enabled);
    [[nodiscard]] bool isReducedMotion() const noexcept
    {
        return m_accessibility.reducedMotion;
    }
    void setAccessibilityState(const AccessibilityState& state);

    [[nodiscard]] TextInputMethodGlobal& textInputMethod() noexcept
    {
        return m_textInputMethod;
    }

    [[nodiscard]] const TextInputMethodGlobal& textInputMethod() const noexcept
    {
        return m_textInputMethod;
    }

    void setPlacementObserver(const PlacementObserver& observer) noexcept
    {
        m_placementObserver = observer;
    }

    void setOverlayInputHooks(const OverlayInputHooks& hooks) noexcept
    {
        m_overlayInputHooks = hooks;
        if (!hooks.onPointerMotion) {
            m_pointerOverOverlay = false;
        }
    }

    [[nodiscard]] bool init(std::unique_ptr<IBackend> backend, std::string_view preferredSocket = {});
    void shutdown();
    [[nodiscard]] bool isShuttingDown() const noexcept
    {
        return m_shuttingDown;
    }

    /// Run one deterministic frame pass without GPU rendering (Phase 1 / headless core tests).
    void tickFrame(std::uint32_t timestampMs);

    // ── Deterministic per-frame system stages (workspace#32 rule 5) ──────
    void applyCommits();
    void runVisibilityAndDamage();
    void buildOutputPlan(OutputId outputId, std::uint64_t bufferKey, OutputFramePlan& outPlan);
    void commitOutputFrame(OutputId outputId, std::uint64_t bufferKey, std::uint64_t presentTimeNs,
                           bool isDirectScanout = false);
    /// Deliver hardware page-flip completion timing for backends with
    /// deliversAsyncPresentation() == true (for example KMS page_flip_handler2).
    void onBackendPageFlipped(OutputId outputId, std::uint64_t presentTimeNs, std::uint64_t sequence,
                              std::uint32_t flags, bool primaryPlaneFlipped = true);
    /// Discard queued presentation feedback and unpin any pending direct-scanout
    /// buffer when an in-flight page flip is aborted (VT switch away or hotplug).
    void onBackendPageFlipDiscarded(OutputId outputId);
    /// An output that drops this many locked frames one after the other cannot show one, for example because each
    /// modeset fails. It goes off until the unlock, because it can still show the desktop, and the lock stops waiting
    /// for it. A lock that is never confirmed cannot be unlocked.
    static constexpr std::uint8_t MaxLockedFrameDiscards = 60;
    /// The renderer could not make the frame that @p outputId needs. A busy GPU causes this for a short time, so an
    /// output goes off for the lock only after MaxLockedFrameFailureNs with no other result.
    void onOutputFrameFailed(OutputId outputId);
    static constexpr std::uint64_t MaxLockedFrameFailureNs = 5'000'000'000ULL;
    /// Evaluate direct scanout eligibility for @p outputId, updating debounced
    /// dmabuf_feedback scanout tranches and preferred_buffer_transform.
    [[nodiscard]] DirectScanoutPlan evaluateOutputDirectScanout(OutputId outputId);
    /// Attempt zero-copy primary-plane direct scanout for @p plan on @p outputId.
    /// Takes ownership of @p acquireSyncFd (closing it even on failure) when >= 0.
    /// On success, pins the client buffer until replaced by a later page flip and
    /// marks all composed swapchain buffers on @p outputId as needing full redraw.
    [[nodiscard]] bool trySubmitDirectScanout(OutputId outputId, const DirectScanoutPlan& plan,
                                              std::uint64_t presentTimeNs, int acquireSyncFd = -1);
    /// Release active and pending direct-scanout buffer pins on @p outputId.
    void releaseOutputDirectScanoutPins(OutputId outputId);
    /// Release direct-scanout pins across all outputs (for example on VT switch away).
    void releaseAllDirectScanoutPins();
    /// Whether @p surfaceId is currently debounced as a direct-scanout candidate on any output.
    [[nodiscard]] bool isSurfaceScanoutCandidate(SurfaceId surfaceId) const noexcept;
    /// Stable KMS bufferKey for a client BufferId (disjoint from swapchain buffer keys).
    [[nodiscard]] static constexpr std::uint64_t clientScanoutBufferKey(BufferId id) noexcept
    {
        return (std::uint64_t{1} << 63) | id.raw;
    }
    /// Mark live held SHM surfaces for re-upload, invalidate all output buffers,
    /// and send configure events to mapped views, layer surfaces, and lock surfaces.
    void requestAllViewsReconfigure();
    /// Push the current cursor image and position to the backend hardware cursor plane
    /// where supported (falling back to software cursor per output on rejection).
    void syncBackendHardwareCursor();
    /// Release all currently pressed keyboard keys and pointer buttons and cancel
    /// any active interactive grab (for example on VT switch away).
    void releaseAllPressedInput(std::uint32_t timeMs);
    void markSurfaceShmUploaded(SurfaceId surfaceId);
    void finishFrame(std::uint32_t timestampMs);
    [[nodiscard]] std::uint64_t presentedFrameSequence() const noexcept
    {
        return m_presentedFrameSequence;
    }

    /// Current CLOCK_MONOTONIC time in nanoseconds (or test override when set).
    [[nodiscard]] std::uint64_t currentMonotonicNs() const noexcept;
    void setClockOverrideNs(std::optional<std::uint64_t> overrideNs) noexcept
    {
        m_clockOverrideNs = overrideNs;
    }

    // ── Damage, cursor, debug mode, and background ───────────────────────
    void damageGlobalRect(const RectI& globalLogicalRect) noexcept;
    /// The same for a picture with @p crop. An output that shows no part of the crop gets no damage. See
    /// Scene::setCrop().
    void damageCroppedRect(const RectI& globalLogicalRect, const RectI& crop) noexcept;
    void damageAllOutputs() noexcept;
    void invalidateOutputBuffers(OutputId outputId) noexcept;

    [[nodiscard]] OutputDamageRing* outputDamageRing(OutputId outputId) noexcept;
    [[nodiscard]] const OutputDamageRing* outputDamageRing(OutputId outputId) const noexcept;
    [[nodiscard]] OutputFrameScheduler* outputScheduler(OutputId outputId) noexcept;
    [[nodiscard]] const OutputFrameScheduler* outputScheduler(OutputId outputId) const noexcept;

    /// Start one tick of the frame clock at @p nowNs. On each output that the compositor paces itself
    /// (FramePacing::VirtualVblank), the frame of this tick presents at the vblank at or before @p nowNs.
    /// Frames outside a tick (forced renders, tests) present at the time of their render.
    void beginFrameTick(std::uint64_t nowNs) noexcept;
    void endFrameTick() noexcept;
    /// The absolute time of the next tick of the frame clock: the earliest next tick of any enabled output.
    [[nodiscard]] std::uint64_t nextFrameTickNs(std::uint64_t nowNs) const noexcept;
    /// True while an enabled output has damage that no frame has shown yet. The frame clock must not
    /// step down then, also when the last tick rendered nothing (an output that was not due).
    [[nodiscard]] bool hasPendingOutputDamage() const noexcept;
    /// True while any timed input state (hot-corner dwell, DnD edge switch, keybind repeat, or FFM delay) is armed.
    [[nodiscard]] bool hasPendingInputTimers() const noexcept;
    /// Whether the frame clock may step down to its idle rate after a tick that rendered
    /// @p renderedOutputs outputs (render.vfrIdle, no pending damage, no effect, no capture, no
    /// armed input timer, and no frame callback that waits for a tick of its own output).
    [[nodiscard]] bool frameClockMayStepDown(std::uint32_t renderedOutputs) const noexcept;
    /// True inside a tick of the frame clock that is a tick of other outputs only.
    [[nodiscard]] bool isOutputSkippedThisTick(OutputId outputId) const noexcept;
    /// False when the running tick is not for @p outputId, or already presented a frame for its vblank.
    [[nodiscard]] bool isOutputDueThisTick(OutputId outputId) const noexcept;
    /// The present time of a frame of @p outputId that renders at @p nowNs.
    [[nodiscard]] std::uint64_t framePresentTimeNs(OutputId outputId, std::uint64_t nowNs) const noexcept;
    /// The earliest time at which content of @p surfaceId that is applied at @p nowNs can reach the screen.
    [[nodiscard]] std::uint64_t predictedPresentNs(SurfaceId surfaceId, std::uint64_t nowNs) const noexcept;

    void setSoftwareCursor(const SoftwareCursorState& cursor) noexcept;
    [[nodiscard]] const SoftwareCursorState& softwareCursor() const noexcept
    {
        return m_cursor;
    }
    [[nodiscard]] RectI scaledCursorLogicalRect(const SoftwareCursorState& cursor) const noexcept;
    [[nodiscard]] CursorThemeCache& cursorThemeCache() noexcept
    {
        return m_cursorThemeCache;
    }
    [[nodiscard]] const CursorThemeCache& cursorThemeCache() const noexcept
    {
        return m_cursorThemeCache;
    }
    [[nodiscard]] std::string effectiveCursorTheme() const;
    [[nodiscard]] std::int32_t effectiveCursorBaseSize() const noexcept;
    [[nodiscard]] const CursorBitmap& resolveCursorSprite(std::uint32_t shape, double outputScale = 1.0) const;

    void setPointerObserver(const PointerObserver& observer) noexcept
    {
        m_pointerObserver = observer;
    }
    void setPointerForceSoftwareCursor(OutputId outputId, bool force);
    void clearPointerForceSoftwareCursor() noexcept;
    [[nodiscard]] bool isPointerForcingSoftwareCursor(OutputId outputId) const noexcept;
    void setPointerTrailActive(OutputId outputId, bool active);
    void clearPointerTrailActive() noexcept;
    [[nodiscard]] bool hasActivePointerTrail(OutputId outputId) const noexcept;
    void setPointerNeedsCursorSprite(bool needed) noexcept
    {
        m_pointerNeedsCursorSprite = needed;
    }
    [[nodiscard]] bool pointerNeedsCursorSprite() const noexcept
    {
        return m_pointerNeedsCursorSprite;
    }

    void setDebugRenderMode(DebugRenderMode mode) noexcept;
    [[nodiscard]] DebugRenderMode debugRenderMode() const noexcept
    {
        return m_debugMode;
    }

    void setBackgroundColor(const std::array<float, 4>& rgba) noexcept;
    [[nodiscard]] const std::array<float, 4>& backgroundColor() const noexcept
    {
        return m_backgroundColor;
    }

    // ── Outputs ──────────────────────────────────────────────────────────
    /// @p bindBackend lets the backend connect its hardware to the new ID. It runs before the placement observer hears
    /// of the output, because the host then applies the configuration of the output, which can change its mode.
    [[nodiscard]] OutputId addOutput(const OutputSpec& spec, const std::function<void(OutputId)>& bindBackend = {});
    bool resizeOutput(OutputId id, std::int32_t pixelWidth, std::int32_t pixelHeight, double fractionalScale);
    bool setOutputMode(OutputId id, std::int32_t pixelWidth, std::int32_t pixelHeight, std::int32_t refreshMilliHz);
    bool setOutputModes(OutputId id, std::vector<OutputModeInfo> modes);
    bool setOutputScale(OutputId id, double fractionalScale);
    bool setOutputTransform(OutputId id, std::int32_t transform);
    bool setOutputPosition(OutputId id, std::int32_t x, std::int32_t y);
    bool setOutputEnabled(OutputId id, bool enabled);
    /// Hold the XWayland report of output changes while several changes apply as one
    /// configuration. The report goes once, when the last scope ends, so the X11 scale never
    /// takes a value that only a half-applied configuration gives. Scopes nest. Use
    /// OutputChangeScope. endOutputChanges() is noexcept on purpose: the scope's destructor calls
    /// it, and an exception from the XWayland reaction must end the process there, as it would in
    /// any destructor.
    void beginOutputChanges() noexcept;
    void endOutputChanges() noexcept;
    bool setOutputPowerMode(OutputId id, bool powerOn);
    void syncBackendOutputPowerMode(OutputId id, bool powerOn);
    void onHardwareOutputPoweredOff(OutputId id);
    [[nodiscard]] bool isOutputHardwareSleeping(OutputId id, const OutputHot& oh) const noexcept
    {
        return !oh.powerOn && m_backend && m_backend->supportsHardwareOutputPower(id);
    }
    [[nodiscard]] bool isOutputHardwarePoweredOff(OutputId id, const OutputHot& oh) const noexcept
    {
        return isOutputHardwareSleeping(id, oh) && !m_backend->hasPendingPageFlip(id);
    }
    bool setOutputAdaptiveSync(OutputId id, bool enabled);
    bool setOutputGammaLut(OutputId id, std::vector<std::uint16_t> red, std::vector<std::uint16_t> green,
                           std::vector<std::uint16_t> blue);
    bool clearOutputGammaLut(OutputId id);
    /// The file that keeps the changes of display tools. Returns false when the file is there and cannot be read.
    bool setOutputConfigPath(std::filesystem::path path);
    /// Keep the present configuration for the present set of monitors. When the file cannot be written, the store
    /// keeps what it had, and the result is false. An output that is off keeps its stored mode, but not one of
    /// @p turnedOff, because the change turned these off and their mode was in use.
    /// VRR, HDR, SDR brightness and the primary output get their present values only for the members that @p chosen
    /// has. The rest keeps the stored ones, because the present ones can be for the session only. Changes that wait
    /// for a confirmation are not a part of it.
    bool saveCurrentOutputConfigProfile(std::span<const OutputId> turnedOff = {},
                                        std::span<const OutputChange> chosen = {});
    /// Apply all of @p changes, or none.
    [[nodiscard]] std::expected<OutputChangeResult, OutputChangeProblem>
    changeOutputs(std::span<const OutputChange> changes, const OutputChangeOptions& options);
    /// Keep the changes that wait for it.
    OutputChangeResult confirmOutputChanges();
    /// Go back to the state before the changes that wait for a confirmation. What the user changed since then stays.
    /// While another virtual terminal is active, this waits until the session is active again.
    void revertOutputChanges();
    [[nodiscard]] bool hasUnconfirmedOutputChanges() const noexcept
    {
        return m_unconfirmedOutputs.has_value();
    }
    /// The state of each output without the changes that nobody confirmed. One output is always on.
    [[nodiscard]] std::vector<OutputState> revertedOutputStates() const;
    [[nodiscard]] OutputId revertedPrimary() const;
    /// End a stored mirror link in each circle of links, so that the links of the host can apply.
    void openMirrorCircles(std::vector<StoredOutputEntry>& entries) const;
    /// The same monitors on the same connectors have the same key.
    [[nodiscard]] std::string currentMonitorSetKey() const;
    /// A display tool gave each output its mode, place, scale, transform and adaptive sync, so these do not go back.
    void acceptOutputEntries();
    /// What the store has for @p id in the present set of monitors, under the configuration of the host.
    [[nodiscard]] std::optional<StoredOutputEntry> storedOutputEntry(OutputId id) const;
    /// The mode to use when a tool turns @p id on and names no mode, or none when the store has no mode for it.
    [[nodiscard]] std::optional<OutputModeInfo> storedOutputMode(OutputId id) const;
    /// Apply what the store has for the present set of monitors, under the configuration of the host. At least one
    /// output stays on. A set that is not stored keeps the values that its outputs have.
    bool applyStoredOutputConfigForCurrentSet();
    [[nodiscard]] OutputConfigStore& outputConfigStore() noexcept
    {
        return m_outputConfigStore;
    }
    bool setSessionStorePath(std::filesystem::path path);
    [[nodiscard]] SessionStore& sessionStore() noexcept
    {
        return m_xdgSessionManagement.store();
    }
    [[nodiscard]] const SessionStore& sessionStore() const noexcept
    {
        return m_xdgSessionManagement.store();
    }
    [[nodiscard]] OutputId outputByName(std::string_view name) const noexcept;
    bool removeOutput(OutputId id);
    void onWlOutputResourceBound(OutputId outputId, wl_resource* outputRes);
    void onWlOutputResourceDestroyed(wl_resource* outputRes);

    [[nodiscard]] IBackend* backend() noexcept
    {
        return m_backend.get();
    }

    [[nodiscard]] const IBackend* backend() const noexcept
    {
        return m_backend.get();
    }

    // ── Surfaces & Subsurfaces ───────────────────────────────────────────
    [[nodiscard]] SurfaceId createSurface(wl_resource* resource);
    void destroySurface(SurfaceId id);
    bool commitSurface(SurfaceId id);
    [[nodiscard]] SurfaceId surfaceIdFromResource(wl_resource* resource) const noexcept;

    [[nodiscard]] SubsurfaceId createSubsurface(SurfaceId surface, SurfaceId parent, wl_resource* resource);
    void destroySubsurface(SubsurfaceId id);
    void setSubsurfaceSync(SubsurfaceId id, bool synchronized);
    [[nodiscard]] bool isEffectivelySynchronized(SurfaceId surface) const noexcept;
    [[nodiscard]] bool isSubsurfaceAncestor(SurfaceId candidateAncestor, SurfaceId surface) const noexcept;

    // ── Frame Callbacks ──────────────────────────────────────────────────
    [[nodiscard]] FrameCallbackId createFrameCallback(SurfaceId surface, wl_resource* resource);
    void unregisterFrameCallback(FrameCallbackId id);

    // ── Buffers, DMA-BUF, Sync & Presentation (Phase 5) ──────────────────
    [[nodiscard]] BufferId registerBuffer(wl_resource* resource, const BufferHot& hot);
    [[nodiscard]] BufferId createDmabufBuffer(ClientDmabufDesc&& desc, wl_resource* resource);
    void destroyBuffer(BufferId id);
    void unregisterBufferByResource(wl_resource* resource);
    [[nodiscard]] BufferId findBufferByResource(wl_resource* resource) const noexcept;
    [[nodiscard]] BufferId resolveBufferResource(wl_resource* resource);

    void setDmabufConfig(dev_t mainDeviceId, std::string_view drmRenderNodePath, std::vector<DrmFormatModifier> formats,
                         const DmabufBackendHooks& hooks);
    void clearDmabufHooks() noexcept
    {
        m_dmabufHooks = DmabufBackendHooks{};
    }

    /// Invoked by Renderer once a GPU release barrier has been submitted for a sampled dma-buf.
    /// Takes ownership of @p renderDoneSyncFd (if >= 0).
    void completeDmabufRelease(BufferId bufferId, int renderDoneSyncFd, SyncTimelineId releaseTimeline,
                               std::uint64_t releasePoint);
    /// Invoked by WlSyncObjGlobal once the release sync_file becomes readable.
    void finishDmabufAsyncRelease(BufferId bufferId);

    [[nodiscard]] SyncTimelineId createSyncTimeline(std::uint32_t drmHandle, wl_resource* resource);
    void refSyncTimeline(SyncTimelineId id) noexcept;
    void unrefSyncTimeline(SyncTimelineId id);
    void detachSyncTimelineResource(SyncTimelineId id);
    void clearSyncPointRefs(SyncPointSnapshot& points);
    void destroySyncTimeline(SyncTimelineId id);

    [[nodiscard]] PresentationFeedbackId createPresentationFeedback(SurfaceId surface, wl_resource* resource);
    void destroyPresentationFeedback(PresentationFeedbackId id);

    [[nodiscard]] WlDmabufGlobal& dmabuf() noexcept
    {
        return m_wlDmabuf;
    }

    [[nodiscard]] WlSyncObjGlobal& syncObj() noexcept
    {
        return m_wlSyncObj;
    }

    [[nodiscard]] WlFifoGlobal& fifo() noexcept
    {
        return m_wlFifo;
    }

    [[nodiscard]] WlCommitTimingGlobal& commitTiming() noexcept
    {
        return m_wlCommitTiming;
    }

    [[nodiscard]] WlPresentationGlobal& presentation() noexcept
    {
        return m_wlPresentation;
    }

    [[nodiscard]] SlotMap<SyncTimelineId, SyncTimelineHot, SyncTimelineCold>& syncTimelines() noexcept
    {
        return m_syncTimelines;
    }

    [[nodiscard]] const SlotMap<SyncTimelineId, SyncTimelineHot, SyncTimelineCold>& syncTimelines() const noexcept
    {
        return m_syncTimelines;
    }

    [[nodiscard]] SlotMap<PresentationFeedbackId, PresentationFeedbackHot, PresentationFeedbackCold>&
    presentationFeedbacks() noexcept
    {
        return m_presentationFeedbacks;
    }

    [[nodiscard]] RegionId createRegion(wl_resource* resource);
    void destroyRegion(RegionId id);
    [[nodiscard]] const RegionCold* regionColdFromResource(wl_resource* resource) const noexcept;

    // ── Input, Seat, Focus & Privileges (Phase 4) ────────────────────────
    void setTestMode(bool enabled) noexcept
    {
        m_testMode = enabled;
    }

    [[nodiscard]] bool isTestMode() const noexcept
    {
        return m_testMode;
    }

    [[nodiscard]] bool isClientPrivileged(wl_client* client) const noexcept;
    void setClientSandboxed(wl_client* client, bool sandboxed) noexcept;

    [[nodiscard]] InputManager& input() noexcept
    {
        return m_input;
    }

    [[nodiscard]] const InputManager& input() const noexcept
    {
        return m_input;
    }

    [[nodiscard]] GlobalShortcutRegistry& globalShortcuts() noexcept
    {
        return m_globalShortcuts;
    }

    [[nodiscard]] const GlobalShortcutRegistry& globalShortcuts() const noexcept
    {
        return m_globalShortcuts;
    }

    void reconcileGlobalShortcutConflicts();

    [[nodiscard]] WlSeatGlobal& seat() noexcept
    {
        return m_wlSeat;
    }

    [[nodiscard]] const WlSeatGlobal& seat() const noexcept
    {
        return m_wlSeat;
    }

    [[nodiscard]] WlPointerGesturesGlobal& pointerGestures() noexcept
    {
        return m_wlPointerGestures;
    }

    [[nodiscard]] WlTabletV2Global& tabletV2() noexcept
    {
        return m_wlTabletV2;
    }

    [[nodiscard]] bool setKeyboardConfig(const KeyboardConfig& config);
    void setKeyboardRepeat(std::int32_t rate, std::int32_t delayMs);
    /// From now on, KeyboardConfig::numlockOnStartup waits for the next start.
    void endKeyboardStartup() noexcept
    {
        m_numlockStartupApplied = true;
    }
    void setInputDeviceConfigs(const InputDeviceConfigs& config);
    void setTouchpadConfig(const TouchpadConfig& config);
    void setTabletConfig(const TabletConfig& config);
    void setFocusConfig(const FocusConfig& config);
    void setCursorConfig(const CursorConfig& config);
    void setGestureConfig(const GestureConfig& config);
    [[nodiscard]] const GestureConfig& gestureConfig() const noexcept
    {
        return m_input.gestureConfig();
    }
    void setScreencastBlockAppIds(std::vector<std::string> patterns);
    [[nodiscard]] const std::vector<std::string>& screencastBlockAppIds() const noexcept
    {
        return m_screencastBlockAppIds;
    }
    [[nodiscard]] bool isViewBlockedFromScreencast(ViewId viewId) const noexcept;
    [[nodiscard]] bool hasAnyScreencastPrivacyTargets() const noexcept;
    [[nodiscard]] bool hasBlockedTabSwitch() const noexcept;
    [[nodiscard]] bool isDrawEntryBlockedFromScreencast(ViewId viewId, SurfaceId surfaceId,
                                                        GhostId ghostId = {}) const noexcept;
    bool setViewPrivate(ViewId viewId, bool isPrivate);
    [[nodiscard]] bool isViewPrivate(ViewId viewId) const noexcept;
    bool setTagPrivate(std::string_view tag, bool isPrivate);
    [[nodiscard]] bool isTagPrivate(std::string_view tag) const noexcept;
    [[nodiscard]] std::vector<std::string> privateTags() const;
    void setPrivacyRedactionMode(PrivacyRedactionMode mode);
    [[nodiscard]] PrivacyRedactionMode privacyRedactionMode() const noexcept
    {
        return m_privacyRedactionMode;
    }
    void setCapturingWithoutPrivateViews(bool omit) noexcept
    {
        m_capturingWithoutPrivateViews = omit;
    }
    [[nodiscard]] bool isCapturingWithoutPrivateViews() const noexcept
    {
        return m_capturingWithoutPrivateViews;
    }
    void setRenderCompatibilityConfig(const RenderCompatibilityConfig& config);
    [[nodiscard]] const RenderCompatibilityConfig& renderCompatibilityConfig() const noexcept
    {
        return m_renderCompat;
    }
    void setFocusPolicy(FocusPolicy policy) noexcept;
    void setRaiseOnClick(bool enabled) noexcept;
    void setRaiseOnFocus(bool enabled) noexcept;
    void advanceInputTimers(std::uint64_t nowNs);
    [[nodiscard]] bool isCursorHiddenByTyping() const noexcept
    {
        return m_cursorHiddenByTyping;
    }
    [[nodiscard]] bool isCursorHiddenByInactivity() const noexcept
    {
        return m_cursorHiddenByInactivity;
    }
    [[nodiscard]] float cursorShakeScale() const noexcept
    {
        return m_cursorShakeScale;
    }
    [[nodiscard]] bool isCursorEffectivelySoftwareForced(OutputId outputId = {}) const noexcept;

    /// Top-down hit test in global logical coordinates (zero heap allocations).
    [[nodiscard]] SurfaceId surfaceAt(double globalX, double globalY, double& outLocalX, double& outLocalY,
                                      ViewId* outView = nullptr, ViewId excludeView = {}) const noexcept;

    /// Set the active view (updates XDG_TOPLEVEL_STATE_ACTIVATED and keyboard focus). During a session lock, this
    /// only records the view, and the unlock updates the clients. A window with an open modal dialog gives the focus to
    /// the dialog, see focusTargetOf().
    void focusView(ViewId viewId);
    /// Bring a window to the front and focus it. A minimized window, a hidden tab and a window on another workspace
    /// show first. False when there is no such window.
    bool showAndFocusView(ViewId viewId);
    /// Marks an act of the user that can choose a window, until the end of the scope. Programs, scripts and the
    /// placement engine change the focus and the order too, and they do not cover a new window: see coverNewViews().
    class UserAct
    {
    public:
        explicit UserAct(Compositor& compositor, bool acts = true) noexcept
            : m_compositor(compositor)
            , m_before(std::exchange(compositor.m_userActs, acts))
        {
        }
        ~UserAct()
        {
            m_compositor.m_userActs = m_before;
        }
        UserAct(const UserAct&) = delete;
        UserAct& operator=(const UserAct&) = delete;

    private:
        Compositor& m_compositor;
        const bool m_before;
    };

    /// Focus the nearest visible window in @p direction from the active view.
    /// Returns false when no candidate exists in that direction (boundary).
    bool focusViewInDirection(WorkspaceDirection direction);
    /// Focus the window that had the focus before the active one, or the active one when a layer surface has the
    /// keyboard. False when no such window can take it.
    bool focusLastView();
    /// Gives the keyboard to the topmost background or bottom layer surface of activeOutput() that takes it, or back to
    /// the last used window when the desktop has it. False when nothing changes, as below a fullscreen window.
    bool focusDesktop();
    /// The window of @p workspace on @p output that had the focus last, or an invalid id.
    [[nodiscard]] ViewId lastFocusedView(WorkspaceId workspace, OutputId output) const;
    /// Selects the next (@p step 1) or the previous (-1) window in the order of the last use, and starts the switch
    /// when none runs. The list has the windows of the workspaces that the outputs show, as the focus history does,
    /// and the minimized ones. With @p sameApp it has only the windows of the app that has the focus. Without a held
    /// modifier, the selected window gets the focus immediately. The steps start at the active window. From the
    /// desktop, the first step goes to it.
    bool stepWindowSwitch(int step, bool sameApp = false);
    /// Selects @p view, when it is in the list. endWindowSwitch() gives it the focus.
    void selectWindowSwitch(ViewId view);
    /// Ends the switch. The selected window comes to the front and gets the focus when @p accept is true.
    void endWindowSwitch(bool accept);
    /// Finds out again if the pointer is over an overlay window, after one appears or goes away below it.
    /// @p mayMoveFocus as in updatePointerFocusAt().
    void refreshPointerOverOverlay(bool mayMoveFocus = true);
    /// The switch that runs, without the windows that closed.
    const WindowSwitch& windowSwitch();
    /// Focus the next (@p step 1) or the previous (-1) window in the order in which the windows opened.
    bool focusAdjacentView(int step);

    /// Input injection entry points (called by WaylandBackend, virtual input, and tests).
    void injectPointerMotionAbsolute(std::uint32_t timeMs, double globalX, double globalY, double dxUnaccel = 0.0,
                                     double dyUnaccel = 0.0);
    void injectPointerMotionRelative(std::uint32_t timeMs, double dx, double dy, double dxUnaccel = 0.0,
                                     double dyUnaccel = 0.0);
    void injectPointerButton(std::uint32_t timeMs, std::uint32_t button, bool pressed);
    void injectPointerAxis(std::uint32_t timeMs, std::uint32_t axis, double value);
    void injectPointerAxisSource(std::uint32_t source);
    void injectPointerAxisStop(std::uint32_t timeMs, std::uint32_t axis);
    void injectPointerAxisDiscrete(std::uint32_t axis, std::int32_t discrete);
    void injectPointerAxisValue120(std::uint32_t axis, std::int32_t value120);
    void injectPointerScrollGroup(std::uint32_t timeMs, std::uint32_t source, bool hasVert, double vertVal,
                                  bool hasVertV120, std::int32_t vertV120, bool vertStop, bool hasHoriz,
                                  double horizVal, bool hasHorizV120, std::int32_t horizV120, bool horizStop);
    void injectPointerFrame();
    /// No client gets a key of a virtual keyboard that is not @p isSeen. It only changes the modifiers.
    void injectKey(std::uint32_t timeMs, std::uint32_t evdevKeycode, bool pressed, bool fromVirtualKeyboard = false,
                   bool isSeen = true);
    /// Emit a wl_keyboard key event with WL_KEYBOARD_KEY_STATE_REPEATED to v10+ clients
    /// when @p evdevKeycode is currently held on the focused surface.
    void injectKeyRepeat(std::uint32_t timeMs, std::uint32_t evdevKeycode);
    void injectModifiers(std::uint32_t depressed, std::uint32_t latched, std::uint32_t locked, std::uint32_t group,
                         bool fromVirtualKeyboard = false);
    void injectSwitchToggle(SwitchEventKind ev);
    /// Runs an action of bindActions() or of a plugin. The value tells whether something changed. A key ignores it.
    std::expected<bool, BindActionError> executeBindAction(std::string_view action);
    /// Changes to the next keyboard layout, or to the one before with -1. False with only one layout.
    bool stepKeyboardLayout(int step);
    bool setKeyboardLayout(std::uint32_t group);

    // ── Pointer gestures (Phase 9) ───────────────────────────────────────
    void injectPointerSwipeBegin(std::uint32_t timeMs, std::uint32_t fingers);
    void injectPointerSwipeUpdate(std::uint32_t timeMs, double dx, double dy);
    void injectPointerSwipeEnd(std::uint32_t timeMs, bool cancelled);
    void injectPointerPinchBegin(std::uint32_t timeMs, std::uint32_t fingers);
    void injectPointerPinchUpdate(std::uint32_t timeMs, double dx, double dy, double scale, double rotation);
    void injectPointerPinchEnd(std::uint32_t timeMs, bool cancelled);
    void injectPointerHoldBegin(std::uint32_t timeMs, std::uint32_t fingers);
    void injectPointerHoldEnd(std::uint32_t timeMs, bool cancelled);
    /// Forward buffered swipe events directly to Wayland clients without re-invoking PlacementObserver.
    void forwardPointerSwipeBeginToClients(std::uint32_t timeMs, std::uint32_t fingers);
    void forwardPointerSwipeUpdateToClients(std::uint32_t timeMs, double dx, double dy);
    void forwardPointerSwipeEndToClients(std::uint32_t timeMs, bool cancelled);

    // ── Tablet v2 devices & events (Phase 9) ─────────────────────────────
    void addTabletDevice(const TabletDeviceInfo& info);
    void removeTabletDevice(std::uint32_t tabletId);
    void addTabletTool(const TabletToolInfo& info);
    void removeTabletTool(std::uint32_t toolId);
    void addTabletPad(const TabletPadInfo& info);
    void removeTabletPad(std::uint32_t padId);
    [[nodiscard]] RectI resolveTabletTargetBounds(std::uint32_t tabletId = 0) const noexcept;
    void injectTabletToolProximity(std::uint32_t toolId, std::uint32_t tabletId, bool inProximity, double normX,
                                   double normY, std::uint32_t timeMs, bool alreadyCalibrated = false,
                                   bool libinputLeftHandedApplied = false);
    void injectTabletToolAxis(std::uint32_t toolId, std::uint32_t tabletId, const TabletToolAxisEvent& ev,
                              bool alreadyCalibrated = false, bool libinputLeftHandedApplied = false);
    void injectTabletToolTip(std::uint32_t toolId, bool down, std::uint32_t timeMs);
    void injectTabletToolButton(std::uint32_t toolId, std::uint32_t button, bool pressed, std::uint32_t timeMs);
    void injectTabletPadButton(std::uint32_t padId, std::uint32_t timeMs, std::uint32_t button, bool pressed);
    void injectTabletPadRing(std::uint32_t padId, std::uint32_t groupIndex, std::uint32_t ringIndex,
                             std::uint32_t source, double angleDegrees, bool stop, std::uint32_t timeMs);
    void injectTabletPadStrip(std::uint32_t padId, std::uint32_t groupIndex, std::uint32_t stripIndex,
                              std::uint32_t source, double position, bool stop, std::uint32_t timeMs);
    void injectTabletPadModeSwitch(std::uint32_t padId, std::uint32_t groupIndex, std::uint32_t timeMs,
                                   std::uint32_t mode);

    // ── Touch screens & wl_touch routing ─────────────────────────────────
    static constexpr std::uint32_t kDefaultVirtualTouchDeviceId = 0xFFFFFF00u;
    void addTouchDevice(const TouchDeviceInfo& info);
    void removeTouchDevice(std::uint32_t touchDeviceId);
    void setVirtualTouchConnected(bool connected);
    void setHostTouchCapability(bool hasTouch);
    [[nodiscard]] bool hasTouchCapability() const noexcept;
    [[nodiscard]] std::uint32_t touchDeviceCount() const noexcept;
    /// What the active touch point @p touchId went to: TouchTargetKind::None when no client and no part of the desktop
    /// took it, and no value when no such point is down.
    [[nodiscard]] std::optional<TouchTargetKind> touchTarget(std::int32_t touchId) const noexcept;
    [[nodiscard]] std::uint32_t activeTouchPointCount() const noexcept
    {
        return m_activeTouchCount;
    }
    [[nodiscard]] OutputId resolveTouchOutput(std::uint32_t touchDeviceId = 0) const noexcept;
    void injectTouchDown(std::uint32_t timeMs, std::int32_t touchId, double normX, double normY,
                         std::uint32_t touchDeviceId = 0, bool alreadyCalibrated = false);
    void injectTouchMotion(std::uint32_t timeMs, std::int32_t touchId, double normX, double normY,
                           std::uint32_t touchDeviceId = 0, bool alreadyCalibrated = false);
    void injectTouchDownGlobal(std::uint32_t timeMs, std::int32_t touchId, double globalX, double globalY,
                               OutputId targetOutput = {}, std::uint32_t touchDeviceId = 0);
    void injectTouchMotionGlobal(std::uint32_t timeMs, std::int32_t touchId, double globalX, double globalY);
    void injectTouchUp(std::uint32_t timeMs, std::int32_t touchId);
    void injectTouchFrame();
    void injectTouchCancel();
    void cancelTouchesForDevice(std::uint32_t touchDeviceId);
    void onTouchSurfaceUnmapped(SurfaceId surfaceId, bool includeSsd = true);

    void syncSoftwareCursorPosition() noexcept;
    /// Warp the pointer to a surface-local coordinate requested by @p client via wp_pointer_warp_v1.
    [[nodiscard]] bool warpPointerForClient(wl_client* client, wl_resource* surfaceRes, wl_resource* pointerRes,
                                            double surfaceX, double surfaceY, std::uint32_t serial);
    /// Forward nested pointer lock/confine transitions to the active backend.
    void notifyHostPointerConstraint(HostPointerConstraint constraint);
    [[nodiscard]] PointerCursorState effectiveCursorState() const noexcept;
    void setCompositorCursorShape(std::uint32_t shape) noexcept;
    void notifyCursorChanged(bool ensureVisible = false) noexcept;

    // ── XDG Shell Entities ───────────────────────────────────────────────
    [[nodiscard]] XdgPositionerId createXdgPositioner(wl_resource* resource);
    void destroyXdgPositioner(XdgPositionerId id);

    /// The client committed a buffer, also when that commit still waits in its queue, or attached one after its last
    /// commit. A buffer that stays after the end of a role counts.
    [[nodiscard]] bool hasAttachedBuffer(SurfaceId surface) const noexcept;
    /// The surface is mapped after the last commit of the client, also when that commit still waits in its queue.
    [[nodiscard]] bool isMappedAfterCommits(SurfaceId surface) const noexcept;

    [[nodiscard]] XdgSurfaceId createXdgSurface(SurfaceId surface, wl_resource* resource);
    void destroyXdgSurface(XdgSurfaceId id);

    [[nodiscard]] XdgToplevelId createXdgToplevel(XdgSurfaceId xdgSurface, wl_resource* resource);
    void destroyXdgToplevel(XdgToplevelId id);
    [[nodiscard]] bool isToplevelAncestor(XdgToplevelId candidateAncestor, XdgToplevelId toplevel) const noexcept;

    [[nodiscard]] XdgPopupId createXdgPopup(XdgSurfaceId xdgSurface, XdgSurfaceId parentXdgSurface,
                                            const XdgPositionerHot& positioner, wl_resource* resource);
    /// The place of @p popupId in its parent. It keeps the popup in the usable area of the output that has its
    /// anchor, and in the whole output when the window of the popup is fullscreen. A popup can cover its own panel.
    [[nodiscard]] RectI placeXdgPopup(XdgPopupId popupId) const;
    void destroyXdgPopup(XdgPopupId id);

    // ── Placement, Workspaces, Transactions & Phase 6 Protocols ──────────
    void setWorkspaceConfig(const WorkspaceConfig& config);
    void setWorkspaceSwitchMode(WorkspaceSwitchMode mode);
    [[nodiscard]] const WorkspaceConfig& workspaceConfig() const noexcept
    {
        return m_workspaceConfig;
    }
    [[nodiscard]] WorkspaceSwitchMode workspaceSwitchMode() const noexcept
    {
        return m_workspaceConfig.mode;
    }
    [[nodiscard]] WorkspaceId createWorkspace(std::string_view name = {}, OutputId targetOutput = {});
    bool removeWorkspace(WorkspaceId id);
    /// Give a workspace a name. An empty name takes the name away.
    bool setWorkspaceName(WorkspaceId id, std::string_view name);
    /// A pinned workspace stays when it is empty.
    bool setWorkspacePinned(WorkspaceId id, bool pinned);
    /// Bring the rows in line with the config: in dynamic mode one empty workspace at the end of each row and
    /// no other empty one, else at least the fixed count. Each round of commits does this.
    void settleWorkspaces();
    /// The empty workspace at the end of the row of @p output. With @p besideActive it is never the active one.
    WorkspaceId spareWorkspace(OutputId output, bool besideActive = false);
    /// Whether the configuration lists the name of @p id, so that the workspace always exists.
    [[nodiscard]] bool isConfiguredWorkspace(WorkspaceId id) const noexcept;
    /// Keeps the empty workspaces while a caller fills them. The row settles when the pause ends.
    void setWorkspaceSettlingPaused(bool paused);
    bool activateWorkspace(WorkspaceId id, OutputId targetOutput = {});
    bool activateWorkspaceByNumber(std::uint32_t number, OutputId targetOutput = {});
    bool activateWorkspaceInDirection(WorkspaceDirection direction, OutputId targetOutput = {}, bool wrap = false);
    /// One step along the row, which wraps when the config says so.
    bool stepWorkspace(WorkspaceDirection direction, OutputId targetOutput = {});
    bool assignWorkspaceToOutput(WorkspaceId id, OutputId outputId);
    [[nodiscard]] WorkspaceId activeWorkspace() const noexcept
    {
        return m_activeWorkspace;
    }
    [[nodiscard]] WorkspaceId activeWorkspaceForOutput(OutputId outputId) const noexcept;
    [[nodiscard]] WorkspaceId workspaceByNumber(std::uint32_t number) const noexcept;
    [[nodiscard]] WorkspaceId workspaceByUuid(std::string_view uuid) const noexcept;
    [[nodiscard]] WorkspaceId workspaceInDirection(WorkspaceId from, WorkspaceDirection direction,
                                                   bool wrap = false) const noexcept;
    [[nodiscard]] const std::vector<WorkspaceId>& orderedWorkspaces() const noexcept
    {
        return m_workspaceOrder;
    }
    [[nodiscard]] std::vector<WorkspaceId> workspacesForOutput(OutputId outputId) const;
    /// 1-based position of @p id in creation/display order, or 0 if not found.
    [[nodiscard]] std::uint32_t workspacePosition(WorkspaceId id) const noexcept;
    /// Workspace at 1-based @p position in display order, or invalid if out of range.
    [[nodiscard]] WorkspaceId workspaceAtPosition(std::uint32_t position) const noexcept;
    bool moveViewToWorkspace(ViewId viewId, WorkspaceId workspaceId);
    bool pinViewToWorkspace(ViewId viewId, WorkspaceId workspaceId);
    bool unpinViewFromWorkspace(ViewId viewId, WorkspaceId workspaceId);
    bool setViewWorkspaces(ViewId viewId, std::span<const WorkspaceId> workspaces);
    [[nodiscard]] std::vector<WorkspaceId> viewWorkspaces(ViewId viewId) const;
    [[nodiscard]] bool isViewOnWorkspace(ViewId viewId, WorkspaceId workspaceId) const noexcept;
    [[nodiscard]] bool isViewVisibleOnActiveWorkspace(ViewId viewId) const noexcept;
    /// The same, but also true for a minimized view.
    [[nodiscard]] bool isViewOfShownWorkspace(ViewId viewId) const noexcept;

    // ── Per-workspace layout modes & multi-tag views (workspace#106) ─────
    /// @p chosen is false when a saved session gives the mode back. A desktop or a part that the user turned off stays
    /// off then.
    /// False for a mode that is not valid, and when placement cannot save the mode, which @p refused tells. The
    /// workspace keeps its old mode then.
    bool setWorkspaceLayoutMode(WorkspaceId id, WorkspaceLayoutMode mode, std::string_view scriptId = {},
                                bool chosen = true, bool* refused = nullptr);
    [[nodiscard]] WorkspaceLayoutMode workspaceLayoutMode(WorkspaceId id) const noexcept;
    [[nodiscard]] std::string_view workspaceLayoutScriptId(WorkspaceId id) const noexcept;
    /// The next mode of @p id in the order scroll, snap, autotile. It passes over a mode that the settings turn off,
    /// also when that leads back to the mode that the workspace has.
    [[nodiscard]] WorkspaceLayoutMode nextWorkspaceLayoutMode(WorkspaceId id) const;
    bool cycleWorkspaceLayoutMode(WorkspaceId id);
    /// The mode after @p mode in the order scroll, snap, autotile. A mode that is not in the order starts it.
    [[nodiscard]] static WorkspaceLayoutMode layoutModeAfter(WorkspaceLayoutMode mode) noexcept;

    static constexpr std::size_t kMaxKnownTags = 64;
    static constexpr std::size_t kMaxTagsPerView = 16;
    [[nodiscard]] static std::string normalizeTagName(std::string_view raw);
    bool addViewTag(ViewId viewId, std::string_view tag);
    bool removeViewTag(ViewId viewId, std::string_view tag);
    bool setViewTags(ViewId viewId, std::span<const std::string> tags);
    [[nodiscard]] std::vector<std::string> viewTags(ViewId viewId) const;
    [[nodiscard]] std::vector<std::string> allKnownTags() const;
    bool setActiveTags(std::span<const std::string> tags, OutputId targetOutput = {});
    bool toggleActiveTag(std::string_view tag, OutputId targetOutput = {});
    void clearActiveTags(OutputId targetOutput = {});
    [[nodiscard]] std::vector<std::string> activeTagsForOutput(OutputId outputId = {}) const;
    [[nodiscard]] std::uint64_t activeTagMaskForOutput(OutputId outputId) const noexcept;
    [[nodiscard]] bool isTagViewActive(OutputId outputId = {}) const noexcept;

    /// The view that was told last that it is active. During a session lock, activeView() can be another one.
    [[nodiscard]] ViewId activatedView() const noexcept
    {
        return m_activatedView;
    }

    [[nodiscard]] ViewId activeView() const noexcept
    {
        return m_input.activeView();
    }
    [[nodiscard]] ViewId viewIdFromStableId(std::string_view stableId) const noexcept;
    [[nodiscard]] ViewId viewIdFromSurface(SurfaceId surface) const noexcept;

    [[nodiscard]] bool isViewMaximized(ViewId viewId) const noexcept;
    [[nodiscard]] bool isViewFullscreen(ViewId viewId) const noexcept;
    /// A window gets another place or workspace now because its output came back or has another area, or because each
    /// output gets its own workspaces. The user does not move it.
    [[nodiscard]] bool isMovingViewsForOutput() const noexcept
    {
        return m_isMovingViewsForOutput;
    }
    /// The output is on and shows a fullscreen window.
    [[nodiscard]] bool outputHasFullscreenView(OutputId outputId) const noexcept;
    /// A fullscreen window covers the output now, also while the output sleeps.
    [[nodiscard]] bool fullscreenViewCoversOutput(OutputId outputId) const noexcept;
    /// fullscreenViewCoversOutput() at the last commit. Each change of it notifies StatePart::FullscreenOutputs.
    [[nodiscard]] bool showedFullscreenView(OutputId outputId) const noexcept
    {
        const OutputHot* const oh = m_outputs.hot(outputId);
        return oh && oh->bitIndex < 64 && (m_fullscreenOutputBits & (std::uint64_t{1} << oh->bitIndex)) != 0;
    }
    [[nodiscard]] ViewSizeHints effectiveViewSizeHints(ViewId viewId) const noexcept;

    /// The client, IPC, or a plugin chooses the next geometry. It is the own one of a view without a place, also when
    /// the view had the geometry of a tile until now. Set @p fromUser to false for client-initiated geometry requests.
    void noteChosenGeometry(ViewId viewId, bool fromUser = true);
    /// The view goes to @p layoutOutput. When it is invalid or off, the output with the most of @p geometry counts.
    bool setViewGeometry(ViewId viewId, const RectI& geometry, bool interactive = false, bool forceConfigure = false,
                         bool skipAnimation = false, OutputId layoutOutput = {});
    bool setViewFloating(ViewId viewId, bool floating);
    bool setViewMaximized(ViewId viewId, bool maximized, bool forceConfigure = false);
    bool setViewFullscreen(ViewId viewId, bool fullscreen, bool forceConfigure = false, OutputId targetOutput = {});
    bool setViewMinimized(ViewId viewId, bool minimized);
    /// set_maximized, unset_maximized, set_fullscreen and unset_fullscreen from the client. The output applies
    /// to set_fullscreen only.
    void handleToplevelStateRequest(XdgToplevelId toplevelId, bool fullscreen, bool enable, OutputId output);
    bool setViewIconGeometry(ViewId viewId, const RectI& iconRect);
    [[nodiscard]] RectI viewIconGeometry(ViewId viewId) const noexcept;
    [[nodiscard]] RectI resolveMinimizeIconRect(ViewId viewId) const noexcept;
    /// The geometry of the view where its running morph, transform or minimize shows it now.
    [[nodiscard]] RectI shownGeometry(ViewId viewId) const noexcept;
    bool setViewSticky(ViewId viewId, bool sticky);
    bool setViewKeepAbove(ViewId viewId, bool keepAbove);
    bool setViewKeepBelow(ViewId viewId, bool keepBelow);
    bool setViewNoBorder(ViewId viewId, bool noBorder);
    /// What the client asks for. The window rules and the commands can hide the border of a window that wants one.
    bool setViewClientNoBorder(ViewId viewId, bool noBorder);
    /// See ViewHot::isSecondaryXwayland. @p parent is the window that it belongs to, when that one has a view.
    void setXwaylandViewSecondary(ViewId viewId, bool secondary, ViewId parent = {});
    /// _NET_WM_STATE_MODAL. It counts only for the focus, and only for a window with a parent that has a view.
    void setXwaylandViewModal(ViewId viewId, bool modal);
    /// Gives a window that opens its place before the user sees it. A client that has not drawn at this size yet is
    /// cropped to it.
    bool placeOpeningView(ViewId viewId, const RectI& content);
    /// The size of the frame that the client drew last.
    [[nodiscard]] RectI committedFrameSize(const ViewHot& vh) const noexcept;
    static constexpr float kMinViewScrollFactor = 0.05f;
    static constexpr float kMaxViewScrollFactor = 10.0f;
    bool setViewOpacity(ViewId viewId, float opacity);
    [[nodiscard]] float viewOpacity(ViewId viewId) const noexcept;
    bool setViewScrollFactor(ViewId viewId, float factor);
    [[nodiscard]] float viewScrollFactor(ViewId viewId) const noexcept;
    bool setViewKeepPlacement(ViewId viewId, bool keep);
    [[nodiscard]] bool isViewKeepPlacement(ViewId viewId) const noexcept;
    bool setViewAnimationsExcluded(ViewId viewId, bool excluded);
    [[nodiscard]] bool isViewAnimationsExcluded(ViewId viewId) const noexcept;
    bool setViewDecorationsExcluded(ViewId viewId, bool excluded);
    [[nodiscard]] bool isViewDecorationsExcluded(ViewId viewId) const noexcept;
    /// Structural surface shielding: returns true for non-managed surfaces (layer-shell,
    /// lockscreen, popups, drag icons, cursor, subsurfaces, XWayland override-redirect)
    /// that window rules must never mutate.
    [[nodiscard]] bool isRuleShieldedSurface(SurfaceId surfaceId) const noexcept;
    [[nodiscard]] bool isRuleShieldedView(ViewId viewId) const noexcept;
    bool moveViewToOutput(ViewId viewId, OutputId outputId);
    void closeView(ViewId viewId);
    void notifyViewMetadataChanged(ViewId viewId);
    void notifyViewSizeHintsChanged(ViewId viewId);

    // ── Server-side decorations (Phase 11) ───────────────────────────────
    void setDecorationMode(DecorationMode mode);
    [[nodiscard]] DecorationMode decorationMode() const noexcept
    {
        return m_decorationMode;
    }
    /// The style that the user configured. Its colors follow the palette, except those that the user set.
    void setDecorationStyle(const DecorationStyle& style);
    /// The colors of the shell. The decorations and the overview follow a change at once.
    void setDecorationPalette(const DecorationPalette& palette);
    [[nodiscard]] const DecorationPalette& decorationPalette() const noexcept
    {
        return m_decorationPalette;
    }
    [[nodiscard]] const DecorationStyle& decorationStyle() const noexcept
    {
        return m_decorationStyle;
    }
    /// Update manifest-derived SVG theme layout metrics and optional paired surface shader pack without changing
    /// user-configured decoration properties.
    void setActiveDecorationThemeRuntime(const DecorationThemeLayoutMetrics& layoutMetrics,
                                         std::string_view surfaceShaderPack);

    void setAppearanceConfig(const AppearanceConfig& config);
    /// The font of the title bars and the overlays, which the shell publishes. Empty is the bundled Manrope of
    /// Phosphor.Design, for a shell with no font that this program can use.
    void setInterfaceFont(const std::string& family);
    [[nodiscard]] const std::string& interfaceFont() const noexcept
    {
        return m_interfaceFont;
    }
    /// The text size of the title bars and the overlays, which the shell publishes. 1 is the size of the design.
    void setInterfaceTextScale(float scale);
    // Draws each title bar again, for a change that no setting holds, such as a new font in the font database.
    void redrawTitlebars();
    [[nodiscard]] const AppearanceConfig& appearanceConfig() const noexcept
    {
        return m_appearanceConfig;
    }

    using PluginActionInvoker =
        std::function<bool(std::string_view pluginId, std::string_view actionName, std::string_view args)>;
    void setPluginActionInvoker(PluginActionInvoker invoker)
    {
        m_pluginActionInvoker = std::move(invoker);
    }

    void setWindowBehaviorConfig(const WindowBehaviorConfig& config);
    [[nodiscard]] const WindowBehaviorConfig& windowBehaviorConfig() const noexcept
    {
        return m_windowBehavior;
    }
    void executeTitlebarAction(ViewId viewId, TitlebarAction action);
    void syncViewInactiveDim(ViewId viewId);
    [[nodiscard]] std::uint32_t effectiveFocusFadeMs() const noexcept;
    [[nodiscard]] bool tryHandleTitlebarWheel(double vertValue);
    void notifyOutputStateChanged(OutputId id);
    void notifyOutputPowerChanged(OutputId id, bool powerOn);
    /// Tell XWayland that the outputs changed. A change that can move the scale or the geometry
    /// of an output calls it after the placement observer heard of the change, so the new
    /// minimum of an X11 window is judged against the outputs as they are now. Inside an
    /// OutputChangeScope, the report waits for the end of the scope.
    void notifyXwaylandOutputsChanged();

    /// Bind or clear the GPU-rasterized design-language title bar texture for @p viewId.
    void setViewTitlebarTexture(ViewId viewId, std::uint64_t externalTextureId);
    /// Bind or clear the GPU-rasterized SVG 9-slice frame and corner ornament texture for @p viewId.
    void setViewFrameTexture(ViewId viewId, std::uint64_t externalTextureId);
    /// Give @p viewId the border size of a rule. The size of the window does not change. An empty rule gives the
    /// border of the style back. Returns whether the rule changed.
    bool setViewBorderRule(ViewId viewId, const WindowBorderRule& rule);
    /// The global part of the frame of @p viewId that its border does not cover. Empty when the border covers nothing.
    [[nodiscard]] RectI viewRectInsideBorder(ViewId viewId) const noexcept;

    /// Configure compositor-native scrolling tab indicators (bar or chips on left or top edge).
    void setTabIndicatorConfig(const TabIndicatorConfig& config);
    [[nodiscard]] const TabIndicatorConfig& tabIndicatorConfig() const noexcept
    {
        return m_tabIndicatorConfig;
    }

    /// Bind or clear the GPU-rasterized chips-mode tab indicator texture for @p groupId.
    void setTabGroupIndicatorTexture(TabGroupId groupId, std::uint64_t externalTextureId);

    /// Compute the indicator outer rect and per-tab segment rects in global logical coordinates. A picture of a
    /// workspace that does not show takes @p anyWorkspace.
    [[nodiscard]] bool computeTabIndicatorLayout(TabGroupId groupId, RectI& outBarRect,
                                                 std::vector<RectI>& outSegmentRects, bool anyWorkspace = false) const;
    /// computeTabIndicatorLayout(), or only the bar when @p outSegmentRects is null.
    [[nodiscard]] bool layOutTabIndicator(TabGroupId groupId, RectI& outBarRect, std::vector<RectI>* outSegmentRects,
                                          bool anyWorkspace) const;

    /// The tab indicator of @p gid, shifted by (@p shiftX, @p shiftY). False when @p oh does not show one.
    [[nodiscard]] bool tabIndicatorLayoutOn(const OutputHot& oh, TabGroupId gid, std::int32_t shiftX,
                                            std::int32_t shiftY, RectI& outBar, std::vector<RectI>& outSegments,
                                            WindowPicture picture = WindowPicture::Screen) const;
    /// The tab indicators on @p oh, from the bottom up. An indicator is not in the scene: it draws right above its
    /// window, with the subsurfaces, and below its popups and its dim. A window above that one covers it.
    [[nodiscard]] std::pmr::vector<TabIndicatorPlace>
    tabIndicatorPlaces(const OutputHot& oh, const std::pmr::vector<DrawListEntry>& drawList) const;
    /// Whether @p entry of @p window is above the tab indicator: a popup with its subsurfaces, or the dim of a window
    /// without the focus. A decoration chain draws the dim with the window, so the dim is below the indicator there.
    [[nodiscard]] bool isAboveTabIndicator(const ViewHot& window, const DrawListEntry& entry) const noexcept;
    /// The index of the first entry of @p drawList that is above all windows: a menu, or one of a layer above them.
    [[nodiscard]] std::size_t firstEntryAboveWindows(const std::pmr::vector<DrawListEntry>& drawList) const noexcept;
    /// Whether the chip of @p tab is glass: not the current tab, not urgent, and the scene can blur.
    [[nodiscard]] bool isGlassChip(const TabGroupHot& group, ViewId tab) const;

    /// Hit-test compositor-native tab indicators at (@p globalX, @p globalY).
    [[nodiscard]] bool hitTestTabIndicator(double globalX, double globalY, TabGroupId& outGroup, ViewId& outView) const;
    /// The tab of an indicator at the point, or false. @p hitSurf and @p hitView are the surface at the point. A
    /// surface or a title bar above the group covers the indicator. The resize border of its own window does not.
    [[nodiscard]] bool tabIndicatorUnder(double globalX, double globalY, SurfaceId hitSurf, ViewId hitView,
                                         TabGroupId& outGroup, ViewId& outTab) const;

    /// Hit-test an integrated SSD titlebar tab strip, reporting tab index and inline close button hit.
    [[nodiscard]] bool hitTestIntegratedTabStrip(double globalX, double globalY, TabGroupId& outGroup, ViewId& outView,
                                                 int& outTabIndex, bool& outOnCloseButton, bool forHover = false) const;

    /// True when @p viewId has the chrome of a tile, a column or a zone (10 px radius, 2 px active ring, zero shadow).
    [[nodiscard]] bool isViewTiled(ViewId viewId) const noexcept;
    /// True when the view has a place in a tiling or scrolling layout, also while it is maximized or fullscreen.
    [[nodiscard]] bool hasTiledPlace(ViewId viewId) const noexcept;
    /// @p layoutOutput when it is on and its layout places the view, or an invalid id. The frame of such a view does
    /// not tell its output: a strip scrolls a column over the output beside it.
    [[nodiscard]] OutputId tileOutput(ViewId viewId, OutputId layoutOutput) const noexcept;
    /// tileOutput() for the place that the view has: that of the layout that it waits for, or else its own. A tile that
    /// is fullscreen on another output has its place on the output from before.
    [[nodiscard]] OutputId ownTileOutput(ViewId viewId) const noexcept;
    /// The part of the screen that shows @p viewId with its decorations. Its menus are not cropped. Empty means that it
    /// shows wherever it is.
    [[nodiscard]] RectI viewCrop(ViewId viewId) const noexcept;
    /// False when the crop of the view takes it away from this point.
    [[nodiscard]] bool isViewShownAt(ViewId viewId, double globalX, double globalY) const noexcept;
    /// False when the crop of the view takes it away from the whole output.
    [[nodiscard]] bool isViewShownOn(ViewId viewId, const OutputHot& oh) const noexcept;
    /// True when the content of the view fits the border of a tile, for a tile or a zone.
    [[nodiscard]] bool hasTileFrame(ViewId viewId) const noexcept;
    /// Gives the view the frame of a zone, or takes it away. The outer frame stays, and the content makes room for the
    /// border. With @p fits false the content and the tiled states wait for the geometry that the caller
    /// sends next.
    void setViewZoneFrame(ViewId viewId, bool hasZone, bool fits = true);

    /// True when @p viewId renders its tab group as an integrated SSD titlebar tab strip.
    [[nodiscard]] bool hasIntegratedSsdTabStrip(ViewId viewId) const noexcept;

    /// Mark or clear the urgent attention flag on @p viewId, updating titlebar chrome and tab indicators. False when
    /// there is no such window, and for a mark on a window that the active modal dialog blocks: the user is there.
    bool setViewUrgent(ViewId viewId, bool urgent);

    /// Emit the indicator of the tabs of @p group, shifted by (@p shiftX, @p shiftY). Without @p blurredBelow the glass
    /// chips get their solid color below them.
    void appendTabIndicatorDraws(const OutputHot& oh, double scale, TabGroupId group, std::int32_t shiftX,
                                 std::int32_t shiftY, std::pmr::vector<QuadDrawItem>& outDraws, bool blurredBelow,
                                 WindowPicture picture, const OverviewMove& move = {}) const;
    /// Emit @p window with its popups and the indicator of its tabs into a pass, shifted by (@p shiftX, @p shiftY).
    /// @p scratch keeps its memory for the next window. A picture of a moving desktop shows the blur behind the window
    /// too, so its pass needs the background of the desktop. The scroll of @p move moves the picture of the window by
    /// whole pixels, so that a scroll changes no size. Without @p cropped the pass gets all of a window with a crop,
    /// for a picture that moves the windows to other places. An @p area takes the place of the crop.
    void appendWindowDraws(const OutputHot& oh, double scale, const ViewHot& window, std::int32_t shiftX,
                           std::int32_t shiftY, std::pmr::vector<DrawListEntry>& scratch, const DrawLists& lists,
                           WindowPicture picture, const OverviewMove& move = {}, bool cropped = true,
                           const RectI& area = RectI{}) const;
    /// The band of the window that takes the dragged window as a tab.
    /// @p area limits the draw in place of the crop of the window, when it is not empty.
    void appendTabDropTargetDraw(const OutputHot& oh, std::int32_t shiftX, std::int32_t shiftY,
                                 std::pmr::vector<QuadDrawItem>& outDraws, const RectI& area = {}) const;
    /// The blurs behind the glass chips of @p group, as draw entries with no node at the place of the window. Only the
    /// chips that @p oh shows with the shift are there. See appendTabIndicatorDraws().
    void appendTabChipBlurs(const OutputHot& oh, TabGroupId group, std::pmr::vector<DrawListEntry>& outEntries,
                            std::int32_t shiftX = 0, std::int32_t shiftY = 0,
                            WindowPicture picture = WindowPicture::Screen) const;
    /// Returns true when it sent a configure with the new size of an unmapped maximized view.
    bool setViewServerDecorations(ViewId viewId, bool enabled);
    void syncViewDecorations(ViewId viewId);
    /// Keeps the blur of the view inside the round corners of its content. The client can blur a part of it only.
    void clipViewBlur(const ViewHot& view);
    /// Sends a configure to each mapped toplevel whose tiled states differ from its last configure. Placement calls
    /// it when it tiles or untiles views, and each frame calls it.
    void syncAllViewTiledStates();
    [[nodiscard]] ExclusiveInsets viewDecorationInsets(ViewId viewId) const noexcept;
    /// The insets the server-side decoration of @p viewId has as a tile (tiled, not maximized,
    /// not fullscreen), whatever its state now. A layout of tiles sizes each slot with them, so
    /// the minimum it plans for does not change when the view floats or tiles.
    [[nodiscard]] ExclusiveInsets viewTileDecorationInsets(ViewId viewId) const noexcept;
    [[nodiscard]] RectI contentToFrameGeometry(ViewId viewId, const RectI& contentGeometry) const noexcept;
    [[nodiscard]] RectI frameToContentGeometry(ViewId viewId, const RectI& frameGeometry) const noexcept;
    [[nodiscard]] RectI viewFrameGeometry(ViewId viewId) const noexcept;
    /// The xdg window geometry in effect for @p viewId, in surface-local coordinates. The frame of the view
    /// (ViewHot::geometry) holds this rectangle of the surface tree. Empty for a view with no xdg surface or
    /// no commit yet: its surface origin is the origin of its frame.
    [[nodiscard]] RectI viewWindowGeometry(ViewId viewId) const noexcept;
    /// The global rectangle of the main surface of @p viewId when its frame is at @p frame.
    [[nodiscard]] RectI viewSurfaceRect(ViewId viewId, const RectI& frame) const noexcept;
    /// The global rectangle that the view draws when its frame is at @p frame: the frame and the surface tree
    /// around it (client-side shadows), without the server-side decoration.
    [[nodiscard]] RectI viewVisualBounds(ViewId viewId, const RectI& frame) const noexcept;
    /// viewVisualBounds() with the tab indicator beside the view.
    [[nodiscard]] RectI viewDamageBounds(ViewId viewId, const RectI& frame) const noexcept;
    /// The bounds of @p surfaceId and its mapped subsurfaces, in its surface-local coordinates.
    [[nodiscard]] RectI surfaceTreeBounds(SurfaceId surfaceId) const noexcept;
    /// The surface rect of @p viewId for the frame @p frame when it differs from the frame (client shadows, or
    /// subsurfaces that make the frame larger) and no crop is active, else an empty rect. A draw of the whole
    /// surface texture covers this rect.
    [[nodiscard]] RectI viewSurfaceTextureRect(ViewId viewId, const RectI& frame) const noexcept;
    /// The rect that the surface texture of a morphing window has around the end of the path. Its content has the live
    /// share of that frame, so the content of a late client stays where it is. An animation pack draws from there. It
    /// shows only the frame, so a crop needs no other rect.
    [[nodiscard]] ExactRect morphTexture(const LayoutCrossfadeState& cf) const noexcept;
    [[nodiscard]] RectI clampContentGeometryToUsableArea(ViewId viewId, const RectI& contentGeometry,
                                                         const RectI& usableArea) const noexcept;
    [[nodiscard]] DecorationHitPart hitTestDecoration(double globalX, double globalY, ViewId& outView) const noexcept;

    // ── Effects, Transformers, Shading, Tab Groups & Workspace Streams (Phase 12) ──
    void setEffectsConfig(const EffectsConfig& config);
    [[nodiscard]] const EffectsConfig& effectsConfig() const noexcept
    {
        return m_effectsConfig;
    }
    /// Keep window animations off whatever an effects config asks for (test mode without --animations).
    void setAnimationsForcedOff(bool forcedOff);
    [[nodiscard]] bool animationsForcedOff() const noexcept
    {
        return m_animationsForcedOff;
    }

    /// Per-namespace layer-shell rules (overview backdrop placement and hide-in-overview).
    void setLayerRules(std::vector<LayerRule> rules);
    [[nodiscard]] const std::vector<LayerRule>& layerRules() const noexcept
    {
        return m_layerRules;
    }
    /// Resolve overview layer rules for @p surfaceId. Returns true when @p surfaceId belongs to a wlr-layer-shell
    /// surface (including child subsurfaces and xdg_popups).
    [[nodiscard]] bool resolveLayerOverviewRule(SurfaceId surfaceId, bool& outOverviewBackdrop,
                                                bool& outHideInOverview) const noexcept;
    [[nodiscard]] SurfaceId topOrOverlayLayerSurfaceAt(double globalX, double globalY, double& outLocalX,
                                                       double& outLocalY) const noexcept;
    [[nodiscard]] bool isKeyOverviewConsumed(std::uint32_t evdevKeycode) const noexcept;

    [[nodiscard]] bool isBackgroundBlurAvailable() const noexcept
    {
        return m_effectsConfig.blurEnabled && m_effectsConfig.blurRadiusPx > 0 && m_effectsConfig.blurStrength > 0.001f;
    }

    /// Cancel all active layout crossfades and release their GPU snapshots (called before device reset).
    void cancelAllLayoutCrossfades();
    /// Release all active detached ghost snapshots and layout crossfades (called before GPU device reset).
    void releaseAllGhostsAndSnapshots();

    /// Detached ghost snapshot table (close/minimize animations decoupled from ViewId lifetime).
    [[nodiscard]] const SlotMap<GhostId, GhostHot, GhostCold>& ghosts() const noexcept
    {
        return m_ghosts;
    }
    [[nodiscard]] std::size_t ghostCount() const noexcept
    {
        return m_ghosts.size();
    }
    [[nodiscard]] const GhostHot* activeGhost(GhostId id) const noexcept;

    /// Advance active 2D transformers, ghosts, layout crossfades, wobbly meshes, and workspace streams.
    /// Returns true if any effect is still animating.
    bool advanceEffects(std::uint64_t nowNs);
    [[nodiscard]] bool hasActiveEffects() const noexcept;
    [[nodiscard]] bool hasPendingCaptures() const noexcept
    {
        return m_extImageCopyCapture.hasPendingCaptures();
    }

    /// Window shading: collapses client body to 0 while keeping SSD title bar visible.
    bool setViewShaded(ViewId viewId, bool shaded);
    [[nodiscard]] bool isViewShaded(ViewId viewId) const noexcept;

    /// Tab groups: stack multiple views into one shared tabbed frame.
    static constexpr double kTabTearOffThresholdPx = 24.0;
    static constexpr double kTabDropMoveThresholdPx = 8.0;
    [[nodiscard]] TabGroupId createTabGroup(ViewId initialView);
    bool addViewToTabGroup(TabGroupId groupId, ViewId viewId);
    bool removeViewFromTabGroup(ViewId viewId);
    bool activateTabInGroup(TabGroupId groupId, ViewId viewId);
    bool cycleTabInGroup(TabGroupId groupId, std::int32_t delta);
    [[nodiscard]] ViewId findTabDropTarget(ViewId draggedView, double globalX, double globalY) const;
    [[nodiscard]] ViewId activeTabDropTarget() const noexcept
    {
        return m_interactiveGrab.tabDropTarget;
    }
    bool mergeViewOrGroupIntoTarget(ViewId draggedView, ViewId targetView);
    /// False for a window that is fullscreen or that a rule hides from others.
    [[nodiscard]] bool canMergeViews(ViewId draggedView, ViewId targetView) const noexcept;
    /// The tab that shows in the group of @p viewId, or @p viewId itself without a group.
    [[nodiscard]] ViewId shownTabFor(ViewId viewId) const noexcept;
    /// The place of a tab group without the maximized or fullscreen state of the tab that shows. Empty when it has no
    /// place: that tab opened in the state, or its client chooses a size now.
    [[nodiscard]] RectI ownTabGroupGeometry(const TabGroupHot& group) const noexcept;
    /// The enabled output with the largest part of a view frame, or an invalid id when no output has a part.
    [[nodiscard]] OutputId outputForFrame(const RectI& frame) const noexcept;
    /// The place of a view without its maximized or fullscreen state. Empty when it has no place: it opened in the
    /// state, or its client chooses a size now.
    [[nodiscard]] RectI ownGeometry(ViewId viewId) const noexcept;
    /// Geometry of the view, or the one asked for while the client did not acknowledge it. A client can still commit
    /// frames of its old size then, and the geometry takes the size of each. For a view in an open layout, ask the
    /// entry of the layout: the target of the layout can come back here.
    [[nodiscard]] RectI requestedGeometry(ViewId viewId) const noexcept;
    /// Frame of the place @p place, with the insets that placeGeometry() removes.
    [[nodiscard]] RectI placeFrame(ViewId viewId, const RectI& place) const noexcept;
    /// Frame of the own place of @p viewId. A tab has the frame of its group, also when its client drew another size.
    [[nodiscard]] RectI ownFrame(ViewId viewId) const noexcept;
    /// Geometry of a place with the frame @p placeFrame, without the insets of the maximized and fullscreen states.
    [[nodiscard]] RectI placeGeometry(ViewId viewId, const RectI& placeFrame) const noexcept;
    /// Geometry that the place @p place has when the view leaves its tab group. A session keeps this one, because the
    /// view opens again without the group. The same as @p place when no tab indicator takes room from it.
    [[nodiscard]] RectI placeWithoutTabs(ViewId viewId, const RectI& place) const noexcept;
    /// The reverse of placeWithoutTabs().
    [[nodiscard]] RectI placeBesideTabs(ViewId viewId, const RectI& place) const noexcept;
    /// Place that an open layout gives the view and that waits for its client, or empty.
    [[nodiscard]] RectI waitingPlace(ViewId viewId) const noexcept;
    /// Record @p place as the geometry that a maximized or fullscreen view goes back to.
    void storePlace(ViewId viewId, const RectI& place) noexcept;
    /// A layout gives the fullscreen view a place or an output. The view keeps the area of its output.
    void placeFullscreenView(const LayoutTransactionTarget& target);
    /// Record in a move grab that a layout gave @p viewId the @p place on @p output, and @p area in its state. A cancel
    /// of the move brings the view there.
    void keepGrabLayout(ViewId viewId, const RectI& place, OutputId output, const RectI& area) noexcept;
    /// The press of @p button began a grab that ended early, so no client gets its release. A button that a mouse bind
    /// took is left out, because the bind takes its release.
    void consumeButtonRelease(std::uint32_t button) noexcept;
    /// The resize ends while the user still holds the button.
    void finishResizeEarly();
    /// The user shows @p next, another tab of the group that the user resizes. The resize of the hidden tab ends.
    void endFreeResizeBeforeTab(ViewId next);
    /// A state of the view ended during its resize, so the size that still waits belongs to that state.
    void dropPendingResize(ViewId viewId) noexcept;
    /// A state of the view ended during its resize. The resize goes on from the place that the view has now.
    void restartResizeGrab(ViewId viewId);
    /// Geometry that the view of @p grab has after the grab. Records the place of a view that is maximized or
    /// fullscreen now.
    [[nodiscard]] RectI settleGrabGeometry(const InteractiveGrabState& grab, bool cancelled) noexcept;
    [[nodiscard]] const SlotMap<TabGroupId, TabGroupHot, TabGroupCold>& tabGroups() const noexcept
    {
        return m_tabGroups;
    }

    /// Zero-copy live PiP corner portals (workspace#106).
    [[nodiscard]] std::uint64_t createPortalMirror(ViewId sourceView, const RectI& geometry = {}, OutputId output = {});
    bool removePortalMirror(std::uint64_t portalId);
    bool removePortalsForView(ViewId sourceView);
    bool togglePortalMirror(ViewId sourceView);
    bool setPortalMirrorGeometry(std::uint64_t portalId, const RectI& geometry);
    [[nodiscard]] const PortalMirror* findPortalMirror(std::uint64_t portalId) const noexcept;
    [[nodiscard]] const std::vector<PortalMirror>& portalMirrors() const noexcept
    {
        return m_portalMirrors;
    }
    [[nodiscard]] bool hasVisiblePortalMirrorOnOutput(OutputId outputId) const noexcept;
    [[nodiscard]] bool isSurfaceMirroredByVisiblePortal(SurfaceId surfaceId, OutputId onlyOutput = {}) const noexcept;
    void damagePortalsForView(ViewId sourceView) noexcept;
    void relocatePortalsForOutputs();
    [[nodiscard]] bool hitTestPortalMirror(double globalX, double globalY, std::uint64_t& outPortalId,
                                           bool& outResizeCorner) const noexcept;
    void appendPortalMirrorDraws(OutputId outputId, const OutputHot& oh,
                                 std::pmr::vector<QuadDrawItem>& outDraws) const;

    /// Smart dropdown scratchpads (workspace#106).
    [[nodiscard]] static std::string normalizeScratchpadName(std::string_view raw);
    bool bindScratchpad(std::string_view name, ViewId viewId, ScratchpadScope scope = ScratchpadScope::Global,
                        std::string_view projectName = {});
    bool unbindScratchpad(std::string_view name);
    bool unbindScratchpadsForView(ViewId viewId);
    bool showScratchpad(std::string_view name);
    bool hideScratchpad(std::string_view name);
    bool toggleScratchpad(std::string_view name);
    [[nodiscard]] const std::vector<ScratchpadEntry>& scratchpads() const noexcept
    {
        return m_scratchpads;
    }
    [[nodiscard]] std::string_view scratchpadNameForView(ViewId viewId) const noexcept;
    void setActiveProjectName(std::string_view projectName);
    /// The name as setActiveProjectName() got it. activeProjectName() is the key of the scratchpads, in small letters.
    [[nodiscard]] std::string_view activeProjectSession() const noexcept
    {
        return m_activeProjectSession;
    }
    [[nodiscard]] std::string_view activeProjectName() const noexcept
    {
        return m_activeProjectName;
    }

    /// Interactive overview drag-and-drop (workspace#106).
    [[nodiscard]] bool computeOverviewTagPills(OutputId outputId, std::vector<OverviewTagPill>& outPills) const;
    /// The place of each part of the overview of @p outputId when the overview is fully open.
    [[nodiscard]] OverviewSections overviewSections(OutputId outputId) const;
    /// The widths of the chips as the interface measured their text. A chip without one has an estimate.
    void setOverviewChipWidths(std::unordered_map<std::string, std::int32_t> widths);
    /// The workspace that the user gives a name in the overview, or an invalid id.
    [[nodiscard]] WorkspaceId overviewRenamedWorkspace() const noexcept
    {
        return m_workspaceStream.overviewRenamedWorkspace;
    }
    /// Starts to name @p workspace in the open overview. An invalid id ends it.
    void setOverviewRenamedWorkspace(WorkspaceId workspace);
    /// Selects @p view, a window of the large workspace of @p outputId, and opens its menu at a global point.
    void openOverviewMenu(OutputId outputId, ViewId view, std::int32_t globalX, std::int32_t globalY);
    void closeOverviewMenu();
    /// The interface gives the sizes of its controls.
    void setOverviewMeasures(const OverviewMeasures& measures);
    /// The placement gives the strips of the workspaces that scroll.
    void setOverviewStrips(std::vector<OverviewStrip> strips);
    /// The snapping workspaces. The placement gives them with each frame of the overview.
    void setOverviewZones(std::vector<OverviewZones> zones);
    /// The places of the tabs in the titles of the large workspace of @p outputId, for a press on one.
    void setOverviewTabs(OutputId outputId, std::vector<OverviewTab> tabs);
    /// Moves the row of cards of @p outputId to the next one that wants attention in the direction @p by, or else to
    /// the next cards. @p by is -1 or 1.
    void stepOverviewCards(OutputId outputId, int by);
    /// The selected window of @p sections can go to a zone.
    [[nodiscard]] bool canFillOverviewZone(const OverviewSections& sections) const noexcept;
    /// True when @p view floats always, such as a dialog, so that no zone can have it.
    [[nodiscard]] bool isOverviewDialog(ViewId view) const noexcept;
    /// The window that the user drags over a zone makes a tab group with the window there, because Shift is down.
    [[nodiscard]] bool overviewDragMakesTab() const noexcept;
    /// Puts @p view in the zone at the index @p zone of OverviewSections::zones. A window in that zone takes the place
    /// of @p view. The overview stays.
    void placeInOverviewZone(OutputId outputId, ViewId view, int zone);
    /// The cards that want attention and that do not show their dot, before (-1) or after (1) the part in view.
    [[nodiscard]] std::vector<std::size_t> askingOverviewCards(const OverviewSections& sections, int by) const;
    /// The windows of @p workspace from the lowest one to the highest one.
    /// @p outCards gets the windows in no zone, which are not in @p out.
    void overviewWindows(OutputId outputId, WorkspaceId workspace, std::vector<OverviewWindow>& out,
                         std::vector<OverviewWindow>* outCards = nullptr) const;
    /// The window of @p windows that the user selected with a key. Without one, the window that the user used last on
    /// @p workspace, or else the highest one.
    [[nodiscard]] ViewId overviewSelectedView(OutputId outputId, WorkspaceId workspace,
                                              std::span<const OverviewWindow> windows,
                                              std::span<const OverviewWindow> cards) const;
    /// @p area with the whole strip of @p windows.
    [[nodiscard]] static RectI overviewContent(const RectI& area, std::span<const OverviewWindow> windows) noexcept;
    /// The tiles of the overview at the current progress of the zoom: the large workspace first, and then each small
    /// one. A small one has no zoomScale, because the interface draws its picture.
    void computeOverviewTiles(OutputId outputId, const OverviewSections& sections,
                              std::vector<WorkspaceStreamTile>& outTiles) const;
    void computeOverviewTiles(OutputId outputId, std::vector<WorkspaceStreamTile>& outTiles) const;
    [[nodiscard]] OverviewHit overviewHitAt(double globalX, double globalY, ViewId excludeView = {}) const;
    /// The window next to the selected one in the direction (@p dx, @p dy), or an invalid id at the edge.
    [[nodiscard]] static ViewId overviewNeighbor(const OverviewSections& sections, std::int32_t dx, std::int32_t dy);
    /// Makes @p workspace the large one, and brings its card into view.
    void selectOverviewWorkspace(WorkspaceId workspace);
    /// Goes to @p view on @p workspace and closes the overview. Without a view, it goes to the workspace.
    void openFromOverview(WorkspaceId workspace, OutputId outputId, ViewId view = {});
    /// Closes the overview and goes back to the workspace where the user opened it.
    void dismissOverview();
    /// Gives the keyboard to the controls of the overview of @p outputId, or back to the windows with an invalid id.
    void setOverviewControlsFocus(OutputId outputId, bool fromEnd = false);
    /// Runs the action of a key in the overview. A modal part of the interface gives the keys that it does not use.
    bool handleOverviewKey(std::uint32_t evdevKeycode, std::uint32_t keysym, std::uint32_t mods);
    /// Moves the strip or the column below the pointer. False when nothing there scrolls.
    bool scrollOverviewAt(double globalX, double globalY, double dx, double dy, bool isSmooth);
    [[nodiscard]] const OverviewDragState& overviewDrag() const noexcept
    {
        return m_overviewDrag;
    }
    void cancelOverviewDrag() noexcept;

    /// Moves the zoom and the scroll positions of the overview to @p nowNs. The renderer calls it before the interface
    /// gets its frame, so that the titles move together with the windows. advanceEffects() does not do it again.
    void advanceOverview(std::uint64_t nowNs);
    /// Workspace streams: overview, 3D cube, 3D overview wall, and switch slide.
    void setWorkspaceOverview(bool active);
    void beginOverviewInteractiveZoom();
    void updateOverviewInteractiveZoom(float progress);
    void endOverviewInteractiveZoom(bool commitOpen);
    [[nodiscard]] bool isWorkspaceOverview() const noexcept
    {
        return m_workspaceStream.overviewActive;
    }
    [[nodiscard]] float overviewProgress() const noexcept
    {
        return m_workspaceStream.overviewProgress;
    }
    [[nodiscard]] bool isOverviewAnimating() const noexcept
    {
        return m_workspaceStream.overviewAnimating;
    }
    [[nodiscard]] bool isOverviewInteractiveZoom() const noexcept
    {
        return m_workspaceStream.overviewInteractive;
    }
    [[nodiscard]] WorkspaceId overviewSelectedWorkspace() const noexcept
    {
        return m_workspaceStream.overviewSelectedWorkspace;
    }
    /// The output below the pointer, or else the default one. The keys of the overview are for it.
    [[nodiscard]] OutputId overviewFocusOutput() const noexcept;
    /// The output with the selected window, which Enter opens. It is overviewFocusOutput(), but when each output has
    /// its own workspaces, the selection stays on its output until the next key.
    [[nodiscard]] OutputId overviewCursorOutput() const noexcept;
    [[nodiscard]] WorkspaceId overviewHoveredWorkspace() const noexcept
    {
        return m_workspaceStream.overviewHoveredWorkspace;
    }
    [[nodiscard]] ViewId overviewHoveredView() const noexcept
    {
        return m_workspaceStream.overviewHoveredView;
    }
    void setWorkspaceCube(bool active);
    [[nodiscard]] bool isWorkspaceCubeActive() const noexcept
    {
        return !m_sessionLocked && m_workspaceStream.mode == WorkspaceStreamMode::Cube;
    }
    void rotateWorkspaceCubeBy(float deltaYawDeg, float deltaPitchDeg = 0.0f);
    void rotateWorkspaceCubeToWorkspace(WorkspaceId id);
    void beginWorkspaceCubeDrag(double globalX, double globalY);
    void updateWorkspaceCubeDrag(double globalX, double globalY);
    void endWorkspaceCubeDrag();
    void setWorkspaceOverview3D(bool active);
    [[nodiscard]] bool isWorkspaceOverview3DActive() const noexcept
    {
        return !m_sessionLocked && m_workspaceStream.mode == WorkspaceStreamMode::Overview3D;
    }
    [[nodiscard]] bool hitTestWorkspaceStream3D(double globalX, double globalY, WorkspaceId& outWorkspace,
                                                double& outLocalX, double& outLocalY) const;
    bool handleWorkspaceStream3DClick(double globalX, double globalY);
    [[nodiscard]] bool isWorkspaceStreamActive() const noexcept
    {
        return !m_sessionLocked && m_workspaceStream.mode != WorkspaceStreamMode::None;
    }
    /// True while the overview or the 3D overview shows every workspace small.
    [[nodiscard]] bool isWorkspaceOverviewShown() const noexcept
    {
        return isWorkspaceStreamActive()
            && (m_workspaceStream.mode == WorkspaceStreamMode::Overview
                || m_workspaceStream.mode == WorkspaceStreamMode::Overview3D);
    }
    [[nodiscard]] bool isWorkspaceStreamActiveForOutput(OutputId outputId) const noexcept
    {
        if (!isWorkspaceStreamActive()) {
            return false;
        }
        if (m_workspaceStream.mode == WorkspaceStreamMode::SwitchSlide && m_workspaceStream.slideOutput.isValid()
            && outputId.isValid()) {
            return m_workspaceStream.slideOutput == outputId;
        }
        return true;
    }
    [[nodiscard]] const WorkspaceStreamState& workspaceStream() const noexcept
    {
        return m_workspaceStream;
    }

    /// Query active transformers for a view (used by FramePlan, Visibility, and hit-testing).
    [[nodiscard]] const WobblyMesh* activeWobblyForView(ViewId viewId) const noexcept;
    [[nodiscard]] bool hasWobblyMeshes() const noexcept
    {
        return !m_wobblyMeshes.empty();
    }
    [[nodiscard]] const Transform2DState* activeTransform2DForView(ViewId viewId) const noexcept;
    [[nodiscard]] const Transform3DState* activeTransform3DForView(ViewId viewId) const noexcept;
    [[nodiscard]] const LayoutCrossfadeState* activeLayoutCrossfadeForView(ViewId viewId) const noexcept;
    /// The animation packs report here if a pack draws the layout crossfade of @p viewId.
    void setLayoutCrossfadeDrawnByPack(ViewId viewId, bool drawnByPack) noexcept;
    [[nodiscard]] std::span<const WobblyMesh> activeWobblyMeshes() const noexcept
    {
        return m_wobblyMeshes;
    }
    /// The renderer reports here if a shader draws the main surface of @p viewId on @p outputId and not its wobbly
    /// mesh. The report is empty if the output does not show the main surface. Returns true if this changes how the
    /// output shows the window.
    bool setWobblyMeshDrawnByShader(ViewId viewId, OutputId outputId, std::optional<bool> drawnByShader) noexcept;
    [[nodiscard]] const HeldMoveState* activeHeldMoveForView(ViewId viewId) const noexcept;
    [[nodiscard]] const TabSwitchState* activeTabSwitchForView(ViewId viewId) const noexcept;
    [[nodiscard]] const std::vector<Transform2DState>& activeTransform2Ds() const noexcept
    {
        return m_transform2Ds;
    }
    [[nodiscard]] const std::vector<Transform3DState>& activeTransform3Ds() const noexcept
    {
        return m_transform3Ds;
    }
    /// Flat ordered per-view transformer stack across all views (sorted by view, zOrder, id).
    [[nodiscard]] std::span<const ViewTransformerEntry> allViewTransformers() const noexcept
    {
        return m_viewTransformers;
    }
    /// Collect ordered active transformers for @p viewId (ascending zOrder).
    void viewTransformersFor(ViewId viewId, std::vector<ViewTransformerEntry>& out) const;
    [[nodiscard]] bool hasActiveViewTransformers(ViewId viewId) const noexcept;
    /// True when @p viewId can run a transformer directly on its single plain surface with zero offscreen capture.
    [[nodiscard]] bool canUseZeroCopyTransformerFastPath(ViewId viewId) const noexcept;
    /// True if the wobbly mesh of @p viewId warps @p node at a global point: a surface of the window, but not one of a
    /// popup.
    [[nodiscard]] bool isOnWobblyMesh(ViewId viewId, NodeId node, double globalX, double globalY) const noexcept;
    /// inverseTransformViewPoint() for the surface of @p viewId with the content node @p contentNode. With
    /// @p mayBeOutside, a point outside of a surface on the mesh continues from its nearest edge, as a drag needs it.
    [[nodiscard]] bool inverseTransformSurfacePoint(ViewId viewId, NodeId contentNode, double globalX, double globalY,
                                                    double& outLocalGlobalX, double& outLocalGlobalY,
                                                    bool mayBeOutside = false) const noexcept;
    /// Apply reverse z-order inverse transforms for @p viewId (Wobbly when @p includeWobbly is true,
    /// then Transform3D and Transform2D). Returns false when the transformed point falls outside the view or is
    /// back-face culled.
    [[nodiscard]] bool inverseTransformViewPoint(ViewId viewId, double globalX, double globalY, double& outLocalGlobalX,
                                                 double& outLocalGlobalY, bool includeWobbly = true) const noexcept;
    /// Set or update a core Transform3D (z = 2) on @p viewId.
    void setViewTransform3D(ViewId viewId, const Transform3DState& state);
    /// Clear any active Transform3D on @p viewId.
    void clearViewTransform3D(ViewId viewId);
    /// Attach a custom shader transformer entry on @p viewId at @p zOrder. Returns a non-zero ID on success.
    [[nodiscard]] std::uint64_t addCustomViewTransformer(ViewId viewId, std::int32_t zOrder, std::uint64_t customTag,
                                                         bool requiresOffscreen = true);
    /// Remove a custom shader transformer entry previously added via addCustomViewTransformer().
    bool removeCustomViewTransformer(ViewId viewId, std::uint64_t transformerId);
    [[nodiscard]] const std::vector<LayoutCrossfadeState>& activeLayoutCrossfades() const noexcept
    {
        return m_layoutCrossfades;
    }
    [[nodiscard]] const std::vector<HeldMoveState>& activeHeldMoves() const noexcept
    {
        return m_heldMoves;
    }
    [[nodiscard]] const std::vector<TabSwitchState>& activeTabSwitches() const noexcept
    {
        return m_tabSwitches;
    }
    [[nodiscard]] bool viewHasNonOpaqueEffect(ViewId viewId) const noexcept;
    /// Where the window, its decorations and its popups are shown now, with the animations of the view.
    [[nodiscard]] RectI shownViewBounds(ViewId viewId) const noexcept;
    /// viewCrop() on @p oh. It is empty on the output that a morph leaves: the crop belongs to the new output.
    [[nodiscard]] RectI viewCropOn(ViewId viewId, const OutputHot& oh) const noexcept;
    /// The part of the content of @p vh that a crop shows, from the origin of the frame. At rest it has the size of the
    /// frame. In a morph it has the content that fills the shown frame.
    [[nodiscard]] RectI contentClip(const ViewHot& vh) const noexcept;

    /// Show-desktop peek animation (desktop.peek: FROM = windows, TO = bare desktop).
    void setDesktopPeek(bool peek);
    [[nodiscard]] bool isDesktopPeekActive() const noexcept
    {
        return !m_sessionLocked && (m_desktopPeek.active || m_desktopPeek.showingBareDesktop);
    }
    [[nodiscard]] const DesktopPeekState& desktopPeekState() const noexcept
    {
        return m_desktopPeek;
    }

    /// Scrolling strip visual state (scrolling.view). @p state replaces the one of the same part of the output.
    void setOutputStripScrollState(OutputId outputId, const StripScrollState& state);
    void clearStripScrollState(const StripId& strip);
    /// Clears the state of each strip of the output.
    void clearOutputStripScrollState(OutputId outputId);
    /// The first strip of the output that scrolls. No strip shows while the session is locked.
    [[nodiscard]] const StripScrollState* activeStripScrollForOutput(OutputId outputId) const noexcept;
    [[nodiscard]] const StripScrollState* activeStripScroll(const StripId& strip) const noexcept;
    [[nodiscard]] std::span<const StripScrollState> stripScrollStates() const noexcept
    {
        return m_stripScrollStates;
    }

    /// Enable optional shader-backed appearance focus / held-move tracking when packs are assigned.
    void setFocusAnimationEnabled(bool enabled) noexcept
    {
        m_focusAnimationEnabled = enabled;
    }
    void setHeldMoveAnimationEnabled(bool enabled) noexcept;

    /// Static BACKGROUND+BOTTOM backdrop revision for per-output optimized_blur_buffer caching.
    void markStaticBackdropDirty() noexcept;
    [[nodiscard]] std::uint64_t staticBackdropRevision() const noexcept
    {
        return m_staticBackdropRevision;
    }

    /// Populate BACKGROUND + BOTTOM draws for @p outputId (called by Renderer only on cache miss).
    void buildStaticBackdropDraws(OutputId outputId, FrameArena& arena,
                                  std::pmr::vector<QuadDrawItem>& outDraws) const noexcept;
    /// True if the static backdrop of @p outputId has a surface with colors that sRGB cannot hold. The answer stays
    /// the same while staticBackdropRevision() does.
    [[nodiscard]] bool hasWideStaticBackdrop(OutputId outputId) const;

    /// Build a multi-pass FramePlan for an active workspace stream (overview or switch slide).
    /// An accent edge around @p target in the overview.
    void appendOverviewEdge(const RectI& target, std::uint16_t radius, double scale, float opacity,
                            std::pmr::vector<QuadDrawItem>& outDraws) const;
    /// Moves the content of @p window, in @p draws from the index @p first on, below the title and the tabs that the
    /// overview draws over it. @p framePx is the place of the window in the picture, and its edges cut the content,
    /// also a shadow that the client draws around its frame. A popup moves with the content and stays whole. @p scale
    /// is the one of the pass.
    void lowerOverviewContent(const OutputHot& oh, double scale, const OverviewWindow& window, const RectI& framePx,
                              std::size_t first, std::pmr::vector<QuadDrawItem>& draws) const;
    /// Gives the draws of a window at @p framePx, in @p draws from the index @p first on, the corners of its edge.
    /// The corners of the window itself get smaller with the zoom, and those of the edge do not.
    void roundOverviewCorners(const OutputHot& oh, const RectI& framePx, std::size_t first,
                              std::pmr::vector<QuadDrawItem>& draws) const;
    [[nodiscard]] bool isPopupDraw(const QuadDrawItem& item) const noexcept;
    /// The edge of @p view at @p framePx in the pass of the large workspace, which has @p scale.
    void appendOverviewWindowEdge(const OutputHot& oh, double scale, ViewId view, bool isSelected, const RectI& framePx,
                                  std::pmr::vector<QuadDrawItem>& outDraws) const;
    void buildWorkspaceStreamPlan(OutputId outputId, FrameArena& arena, FramePlan& outPlan) const noexcept;

    /// Build a multi-pass FramePlan for an active desktop.peek transition or bare-desktop hold.
    void buildDesktopPeekPlan(OutputId outputId, FrameArena& arena, FramePlan& outPlan) const noexcept;

    /// Build a multi-pass FramePlan for an active scrolling.view strip transition on @p outputId.
    void buildStripScrollPlan(OutputId outputId, FrameArena& arena, FramePlan& outPlan) const noexcept;

    /// Start a 2D open/fade/scale or focus transformer on @p viewId.
    void startViewTransform2D(ViewId viewId, float fromScaleX, float fromScaleY, float fromOpacity,
                              std::uint32_t durationMs);
    void startViewFocusAnimation(ViewId viewId, std::uint32_t durationMs = 0);
    /// Start a geometry morph transition with explicit kind (LayoutSwitch / PlaceIn / PlaceOut).
    /// @p shownBy is how far from @p oldGeom the view is shown. Without it, the view is at @p oldGeom, or at its place
    /// in the strip when that is out of view.
    void startGeometryMorph(ViewId viewId, const RectI& oldGeom, const RectI& newGeom,
                            LayoutCrossfadeKind kind = LayoutCrossfadeKind::LayoutSwitch,
                            const std::optional<std::array<std::int32_t, 2>>& shownBy = {});
    /// Start a held interactive move animation state (wobble / phosphor-vortex).
    void beginHeldMove(ViewId viewId, double pointerX, double pointerY);
    void updateHeldMove(ViewId viewId, const RectI& newGeom, double pointerX, double pointerY);
    void endHeldMove(ViewId viewId);
    /// Start a scrolling tab switch transition capturing @p outgoingView into uOldWindow.
    void startTabSwitch(ViewId outgoingView, ViewId incomingView, bool reversed = false, std::uint32_t durationMs = 0);
    void cancelTabSwitch(ViewId viewId);
    void cancelAllTabSwitches();
    /// Cancel any active layout crossfade on @p viewId (called on drag start or teardown).
    void cancelLayoutCrossfade(ViewId viewId);
    /// The same as captureViewComposite(), for an animation. @p outOpacity is the opacity that the animation has to
    /// give to the picture: that of the view, or 1 when the picture has it.
    [[nodiscard]] bool captureForAnimation(ViewId viewId, SnapshotCaptureFlags flags, SnapshotCaptureResult& outResult,
                                           float& outOpacity);
    /// Capture a view composite snapshot using the installed SnapshotHooks.
    [[nodiscard]] bool captureViewComposite(ViewId viewId, SnapshotCaptureFlags flags,
                                            SnapshotCaptureResult& outResult) const;
    /// The view as its running animation shows it, for an animation that replaces that one. False when nothing moves
    /// the view, or when the capture fails. Call it before the running animation is canceled. isPrivate in the result
    /// tells if the picture also shows a private window.
    [[nodiscard]] bool captureShownView(ViewId viewId, SnapshotCaptureFlags flags, SnapshotCaptureResult& outResult);
    /// See GhostHot::uncroppedOutputs, for a ghost that takes the place of the running animation.
    [[nodiscard]] std::uint64_t uncroppedOutputs(ViewId viewId) const noexcept;
    /// Spawn a detached close ghost if animations are enabled and @p viewId is visible.
    GhostId spawnCloseGhostIfEligible(ViewId viewId);
    /// Cancel any active minimize/unminimize ghosts referencing @p viewId.
    void cancelGhostsForView(ViewId viewId);
    /// Destroy one detached ghost and release its GPU snapshot.
    void destroyGhost(GhostId ghostId);
    /// Destroy all detached ghosts bound to @p outputId.
    void destroyGhostsForOutput(OutputId outputId);
    /// Destroy all detached ghosts and release their GPU snapshots.
    void destroyAllGhosts();
    /// Sync ghost scene-node visibility against the active workspace.
    void syncGhostVisibility();
    /// True if @p viewId currently has a paint-retained minimize Transform2D animation running.
    [[nodiscard]] bool hasActiveMinimizeTransform(ViewId viewId) const noexcept;
    /// Sync optional ext-background-effect-v1 blur node for @p surfaceId.
    void syncSurfaceBackgroundBlur(SurfaceId surfaceId);
    /// Clean up all active effects/transformers referencing @p viewId.
    void clearViewEffects(ViewId viewId);
    /// End the grab, the tab and the layout entry of @p viewId, which is not mapped any more. The next tab of its group
    /// takes the place of the group.
    void releaseUnmappedView(ViewId viewId);

    // ── XWayland integration (Phase 10) ──────────────────────────────────
    void setXwaylandHooks(const XwaylandHooks& hooks) noexcept
    {
        m_xwaylandHooks = hooks;
    }
    void setXwaylandClient(wl_client* client) noexcept;
    /// The process that the X11 client of @p viewId tells in _NET_WM_PID.
    void setXwaylandProcessId(ViewId viewId, std::int32_t processId);
    /// The process of the app that made the window, or 0 when it is not known.
    [[nodiscard]] std::int32_t viewProcessId(ViewId viewId) const;
    /// The place of @p viewId in the order of the last focus. 0 is the last one, and -1 had no focus yet.
    [[nodiscard]] int focusOrderOf(ViewId viewId) const;
    void setXwaylandScale(double scale);
    [[nodiscard]] double xwaylandScale() const noexcept
    {
        return m_xwaylandScale;
    }
    [[nodiscard]] XwaylandShellGlobal& xwaylandShell() noexcept
    {
        return m_xwaylandShell;
    }
    [[nodiscard]] ViewId createXwaylandView(SurfaceId surfaceId, const RectI& geometry, std::string_view title,
                                            std::string_view appId, const ViewSizeHints& hints);
    void attachXwaylandViewSurface(ViewId viewId, SurfaceId surfaceId);
    void detachXwaylandViewSurface(ViewId viewId);
    void updateXwaylandViewMetadata(ViewId viewId, std::string_view title, std::string_view appId,
                                    const ViewSizeHints& hints);
    /// Store new size hints of an X11 view and report nothing. Returns whether they changed. A caller
    /// that changes the hints of many views stores them all first, then calls
    /// notifyViewSizeHintsChanged() for each changed view, so every report sees the new hints.
    /// It does not check that the view is an X11 view: the hints are the view's own limits, and
    /// effectiveViewSizeHints() joins them with the xdg_toplevel limits. Tests use that to stand
    /// in for an XWayland scale change on a Wayland view.
    [[nodiscard]] bool setXwaylandViewSizeHints(ViewId viewId, const ViewSizeHints& hints);
    void updateXwaylandViewGeometryFromClient(ViewId viewId, const RectI& geometry);
    /// The place that a maximized or fullscreen view goes back to. Empty for a view without a state.
    [[nodiscard]] RectI placeOfState(ViewId viewId) const noexcept;
    /// The client asked for @p place while its maximized or fullscreen view was not mapped. The view goes to the output
    /// of that place. The place itself counts only with @p stateEnds, when the client also removed the state: a client
    /// with a state asks for the area that it had.
    void setPlaceOfUnmappedState(ViewId viewId, const RectI& place, bool stateEnds);
    void setXwaylandViewMapped(ViewId viewId, bool mapped);
    /// The view unmaps now, and placement takes the states of its rules from it.
    [[nodiscard]] bool isXwaylandViewUnmapping(ViewId viewId) const noexcept
    {
        return viewId.isValid() && m_unmappingXwaylandView == viewId;
    }
    void destroyXwaylandView(ViewId viewId);
    void mapXwaylandOverrideRedirect(SurfaceId surfaceId, const RectI& geometry);
    void updateXwaylandOverrideRedirect(SurfaceId surfaceId, const RectI& geometry);
    void unmapXwaylandOverrideRedirect(SurfaceId surfaceId);
    [[nodiscard]] bool beginXwaylandTransactionConfigure(ViewId viewId, const RectI& targetRect, bool resizing,
                                                         std::uint64_t& outSyncSerial);
    void endXwaylandTransactionConfigure(ViewId viewId, std::uint64_t syncSerial);
    void onXwaylandSyncAcked(ViewId viewId, std::uint64_t syncSerial);

    /// The layout of @p strip scrolls by @p x and @p y, and the picture of the strip starts where the strip was. Each
    /// window of the strip stays where it is shown until it gets a new geometry. Call this before the windows get their
    /// targets.
    void scrollStrip(const StripId& strip, std::int32_t x, std::int32_t y);
    /// The geometry of a view has a new place in a strip, or none. The morph of the view goes on from where it was.
    void setStripPlace(ViewId viewId, const StripPlace& place);
    /// The view of @p entry gets its target, with the scroll that the target has.
    void takeStripPlace(const LayoutTransactionEntry& entry);
    /// The layout of @p output changed, or of each output when it is invalid, so its strips can have other places for
    /// their windows. See refreshStripPlaces().
    void noteStripChange(OutputId output);
    /// Brings the records of the tiles up to date with the strips that changed. The record of a tile that does not show
    /// has the distance from its place, and a tile that does not wait is in the strip that has a place for it. A window
    /// that is shown while it waits for its client keeps its record, because it must not jump. One that waits for a
    /// place out of view keeps it too. The windows of @p next start to wait now.
    void refreshStripPlaces(std::span<const LayoutTransactionTarget> next = {});
    /// The places that the strips of @p output have for their windows.
    [[nodiscard]] std::vector<OverviewStripPlace> stripPlacesOn(OutputId output) const;
    [[nodiscard]] bool isOutOfView(const RectI& frame) const noexcept;
    /// How far @p frame of @p viewId is from its place in a strip on @p output, when the layout keeps it out of view.
    /// Zero in view. Nothing when the view is out of view and no strip that shows has a place for it.
    [[nodiscard]] std::optional<std::array<std::int32_t, 2>> parkedOffset(ViewId viewId, OutputId output,
                                                                          const RectI& frame) const;
    /// The same for a frame that is out of view, when the caller has the places.
    [[nodiscard]] static std::optional<std::array<std::int32_t, 2>>
    parkedFrom(std::span<const OverviewStripPlace> places, ViewId viewId, const RectI& frame) noexcept;

    /// Tells the morph of @p viewId the size of @p target, which the view gets now. The client can commit its old size
    /// before the next frame. With @p followsResize, the morph takes each new target at once.
    void setMorphTargetSize(ViewId viewId, const RectI& target, bool followsResize) noexcept;

    /// Start an atomic multi-window layout transaction. Returns 0 if no live views were targeted.
    std::uint64_t beginLayoutTransaction(std::span<const LayoutTransactionTarget> targets,
                                         std::uint64_t timeoutNs = LayoutTransactionManager::kDefaultTimeoutNs);
    /// @p layoutOutput is the output whose layout gives the target. It counts for a tile. For another view, the output
    /// with the most of the target counts.
    void applyTransactionViewGeometry(ViewId viewId, const RectI& targetRect, bool cropLateClient,
                                      std::uint32_t expectedSerial = 0, const RectI& placeFrame = {},
                                      OutputId layoutOutput = {});
    /// Crop the content of @p viewId to its current geometry until a layout transaction applies
    /// its target (a commit of an old target was released early), or until the client acknowledges
    /// @p expectedSerial when non-zero.
    void cropViewUntilLayoutCompletes(ViewId viewId, std::uint32_t expectedSerial = 0);
    /// Send an X11 window its view's geometry again after a layout that configured it was
    /// cancelled, and end the view's crop when the committed content fits that geometry.
    void restoreXwaylandViewAfterCancelledLayout(ViewId viewId);
    /// True while a layout waits that has a target for @p viewId, or for another view on its output.
    [[nodiscard]] bool layoutWaitsFor(ViewId viewId) const noexcept;
    /// Take @p viewId out of its layout transaction, so that it applies no target to it,
    /// and give the view @p geometry with a configure. A commit that the transaction held shows
    /// the old target, which can be larger than @p geometry. An XWayland view then crops its
    /// content to @p geometry until a commit fits. Returns what setViewGeometry() returns.
    bool releaseViewFromLayoutTransaction(ViewId viewId, const RectI& geometry, OutputId layoutOutput = {});
    void drainUnlockedCommits();

    [[nodiscard]] LayoutTransactionManager& layoutTransactions() noexcept
    {
        return m_layoutTransactions;
    }
    [[nodiscard]] const LayoutTransactionManager& layoutTransactions() const noexcept
    {
        return m_layoutTransactions;
    }

    // Client/compositor interactive move and resize grabs.
    void requestInteractiveMove(XdgToplevelId toplevelId, wl_client* client, std::uint32_t serial);
    void requestInteractiveResize(XdgToplevelId toplevelId, wl_client* client, std::uint32_t serial,
                                  std::uint32_t edges);
    bool beginInteractiveMove(ViewId viewId, std::uint32_t triggerButton = 0);
    bool beginInteractiveResize(ViewId viewId, std::uint32_t edges, std::uint32_t triggerButton = 0);
    void endInteractiveGrab(bool cancelled, bool restorePointerFocus = true, std::uint32_t eventTimeMs = 0);
    [[nodiscard]] const InteractiveGrabState& interactiveGrab() const noexcept
    {
        return m_interactiveGrab;
    }

    // Phase 6 Wayland protocol callbacks into core.
    /// Tells the X11 window manager the states of the view, so the client can read them.
    void notifyXwaylandViewState(ViewId viewId);
    /// Focuses the view, or marks it as urgent when the focus policy does not allow that. @p byUserAction is true when
    /// the client proves that an input event of the user led to the request.
    void handleSurfaceActivationRequest(SurfaceId targetSurface, SurfaceId sourceSurface, std::string_view appId,
                                        bool byUserAction);
    void setToplevelParent(XdgToplevelId childToplevel, XdgToplevelId parentToplevel);
    void setToplevelDialog(XdgToplevelId toplevelId, bool isDialog);
    /// @p roleEnds tells that the client did not ask for the end of the modal state, but ended the role of the dialog.
    void setToplevelModal(XdgToplevelId toplevelId, bool isModal, bool roleEnds = false);
    /// The window that the modal dialog @p viewId blocks. It is not valid for each other window.
    [[nodiscard]] ViewId windowBlockedBy(ViewId viewId) const;
    /// True when the active window is a modal dialog of @p viewId, or a modal dialog of such a dialog.
    [[nodiscard]] bool isBlockedByActiveView(ViewId viewId) const;
    [[nodiscard]] bool isEffectiveDialog(XdgToplevelId toplevelId) const noexcept;
    void setToplevelIcon(XdgToplevelId toplevelId, ToplevelIconData icon);
    void setToplevelTag(XdgToplevelId toplevelId, std::string_view tag);
    void setToplevelDescription(XdgToplevelId toplevelId, std::string_view description);
    void handleSystemBell(SurfaceId surfaceId);
    void setForeignParent(XdgToplevelId childToplevel, XdgToplevelId parentToplevel);
    void clearForeignParent(XdgToplevelId childToplevel, XdgToplevelId expectedParent);

    [[nodiscard]] XdgActivationGlobal& xdgActivation() noexcept
    {
        return m_xdgActivation;
    }
    [[nodiscard]] XdgDialogGlobal& xdgDialog() noexcept
    {
        return m_xdgDialog;
    }
    [[nodiscard]] XdgToplevelIconGlobal& xdgToplevelIcon() noexcept
    {
        return m_xdgToplevelIcon;
    }
    [[nodiscard]] XdgToplevelTagGlobal& xdgToplevelTag() noexcept
    {
        return m_xdgToplevelTag;
    }
    [[nodiscard]] XdgSystemBellGlobal& xdgSystemBell() noexcept
    {
        return m_xdgSystemBell;
    }
    [[nodiscard]] const XdgSystemBellGlobal& xdgSystemBell() const noexcept
    {
        return m_xdgSystemBell;
    }
    [[nodiscard]] XdgSessionManagementGlobal& xdgSessionManagement() noexcept
    {
        return m_xdgSessionManagement;
    }
    [[nodiscard]] const XdgSessionManagementGlobal& xdgSessionManagement() const noexcept
    {
        return m_xdgSessionManagement;
    }
    [[nodiscard]] XdgForeignGlobal& xdgForeign() noexcept
    {
        return m_xdgForeign;
    }

    [[nodiscard]] SlotMap<WorkspaceId, WorkspaceHot, WorkspaceCold>& workspaces() noexcept
    {
        return m_workspaces;
    }
    [[nodiscard]] const SlotMap<WorkspaceId, WorkspaceHot, WorkspaceCold>& workspaces() const noexcept
    {
        return m_workspaces;
    }

    // ── Phase 7a: Layer Shell, Session Lock, Idle & Surface Extensions ───
    [[nodiscard]] LayerSurfaceId createLayerSurface(SurfaceId surface, OutputId output, std::uint32_t layer,
                                                    std::string_view namespaceName, wl_resource* resource);
    void destroyLayerSurface(LayerSurfaceId id);
    void recomputeOutputLayers(OutputId outputId, bool notifyWorkArea = true);
    bool attachPopupToLayerSurface(XdgPopupId popupId, LayerSurfaceId layerId);

    [[nodiscard]] SessionLockSurfaceId createSessionLockSurface(SurfaceId surface, OutputId output,
                                                                wl_resource* resource);
    void destroySessionLockSurface(SessionLockSurfaceId id);
    void setSessionLocked(bool locked);
    /// Take the lock surfaces of a lock client that is gone off the screen, and tell the session observer.
    void onSessionLockClientLost();
    void notifySessionLockLatched();
    [[nodiscard]] bool isSessionLocked() const noexcept
    {
        return m_sessionLocked;
    }

    void notifyUserActivity(UserActivity activity = UserActivity::Input);
    /// Turn an output dark. The next input turns it on again, or with @p wakesOnInput false only a call of
    /// setOutputPowerMode() or turnAllOutputsOn(). A lock of the session ends @p wakesOnInput false.
    bool turnOutputOff(OutputId id, bool wakesOnInput);
    /// The next input does not turn the output on any more, except while the session is locked and after the unlock.
    void forgetOutputWake(OutputId id);
    /// The program that made the output dark is gone, so the next input turns it on. An output that turnOutputOff()
    /// made dark in the meantime keeps its rule.
    void wakeOutputOnInput(OutputId id);
    /// The user is idle, so each output goes dark until turnOutputsOnAfterIdle().
    void turnOutputsOffByIdle();
    /// The outputs of turnOutputsOffByIdle(). Another one that is dark stays dark.
    void turnOutputsOnAfterIdle();
    /// Turn each output on. An output that does not come on gets another try at the unlock and when the user does
    /// something.
    void turnAllOutputsOn();
    void advanceIdleTimers(std::uint64_t nowNs);

    [[nodiscard]] WlViewporterGlobal& viewporter() noexcept
    {
        return m_wlViewporter;
    }
    [[nodiscard]] WlFractionalScaleGlobal& fractionalScale() noexcept
    {
        return m_wlFractionalScale;
    }
    [[nodiscard]] WlSinglePixelBufferGlobal& singlePixelBuffer() noexcept
    {
        return m_wlSinglePixelBuffer;
    }
    [[nodiscard]] XdgDecorationGlobal& xdgDecoration() noexcept
    {
        return m_xdgDecoration;
    }
    [[nodiscard]] WlContentTypeGlobal& contentType() noexcept
    {
        return m_wlContentType;
    }
    [[nodiscard]] ExtBackgroundEffectGlobal& backgroundEffect() noexcept
    {
        return m_extBackgroundEffect;
    }
    [[nodiscard]] WlSecurityContextGlobal& securityContext() noexcept
    {
        return m_wlSecurityContext;
    }
    [[nodiscard]] ExtIdleGlobal& idle() noexcept
    {
        return m_extIdle;
    }
    [[nodiscard]] WlrLayerShellGlobal& layerShell() noexcept
    {
        return m_wlrLayerShell;
    }
    [[nodiscard]] ExtSessionLockGlobal& sessionLock() noexcept
    {
        return m_extSessionLock;
    }

    [[nodiscard]] WlDataDeviceGlobal& dataDevice() noexcept
    {
        return m_wlDataDevice;
    }

    [[nodiscard]] ForeignToplevelGlobal& foreignToplevel() noexcept
    {
        return m_foreignToplevel;
    }

    [[nodiscard]] ExtWorkspaceGlobal& extWorkspace() noexcept
    {
        return m_extWorkspace;
    }

    [[nodiscard]] WlrOutputManagementGlobal& outputManagement() noexcept
    {
        return m_wlrOutputManagement;
    }

    [[nodiscard]] WlrOutputPowerGlobal& outputPower() noexcept
    {
        return m_wlrOutputPower;
    }

    [[nodiscard]] WlrGammaControlGlobal& gammaControl() noexcept
    {
        return m_wlrGammaControl;
    }

    void attachDragIconNode(SurfaceId surfaceId);

    /// Scene root node for a layer-shell layer (0=Background, 1=Bottom, 2=Top, 3=Overlay).
    [[nodiscard]] NodeId layerRoot(std::uint32_t layer) const noexcept
    {
        return layerRootNode(layer);
    }
    [[nodiscard]] bool isLayerAboveWindows(NodeId layer) const noexcept
    {
        return layer == m_layerTop || layer == m_layerOverlay || layer == m_layerLock;
    }

    /// Scene root node for normal application windows.
    [[nodiscard]] NodeId windowsLayerRoot() const noexcept
    {
        return m_layerWindows;
    }

    /// Re-evaluate keyboard focus across session lock, in-process overlays, layer surfaces, and active view.
    void refreshKeyboardFocus()
    {
        updateLayerKeyboardFocus();
    }

    /// True when an in-process overlay currently holds exclusive keyboard interactivity (and session is unlocked).
    [[nodiscard]] bool hasExclusiveOverlayKeyboard() const noexcept;

    /// Clear pointer hover/grab on in-process overlays (called when a grab, DnD, or session lock starts).
    void clearOverlayPointerFocus();

    [[nodiscard]] SlotMap<LayerSurfaceId, LayerSurfaceHot, LayerSurfaceCold>& layerSurfaces() noexcept
    {
        return m_layerSurfaces;
    }
    [[nodiscard]] const SlotMap<LayerSurfaceId, LayerSurfaceHot, LayerSurfaceCold>& layerSurfaces() const noexcept
    {
        return m_layerSurfaces;
    }

    [[nodiscard]] SlotMap<SessionLockSurfaceId, SessionLockSurfaceHot, SessionLockSurfaceCold>&
    sessionLockSurfaces() noexcept
    {
        return m_sessionLockSurfaces;
    }
    [[nodiscard]] const SlotMap<SessionLockSurfaceId, SessionLockSurfaceHot, SessionLockSurfaceCold>&
    sessionLockSurfaces() const noexcept
    {
        return m_sessionLockSurfaces;
    }

    // ── Stacking List & Accessors ────────────────────────────────────────
    [[nodiscard]] const std::vector<ViewId>& stackingOrder() const noexcept
    {
        return m_stackingOrder;
    }
    /// The windows in the order in which they came to the front, without their layers. The last one is the window that
    /// the user had in front last, also when another one stays above it.
    [[nodiscard]] const std::vector<ViewId>& raiseOrder() const noexcept
    {
        return m_raiseOrder;
    }

    /// Bring @p id to the front of its StackLayer. Its dialogs stay in front of it.
    void raiseView(ViewId id);
    /// Put @p id behind the others of its StackLayer. A dialog stays in front of its parent, but
    /// not when it is to stay below the other windows.
    void lowerView(ViewId id);

    [[nodiscard]] Display& display() noexcept
    {
        return m_display;
    }

    [[nodiscard]] const Display& display() const noexcept
    {
        return m_display;
    }

    [[nodiscard]] Scene& scene() noexcept
    {
        return m_scene;
    }

    [[nodiscard]] const Scene& scene() const noexcept
    {
        return m_scene;
    }

    [[nodiscard]] FrameArena& frameArena() noexcept
    {
        return m_frameArena;
    }

    [[nodiscard]] FrameArena& scratchArena() noexcept
    {
        return m_scratchArena;
    }

    [[nodiscard]] CommitQueueManager& commitQueues() noexcept
    {
        return m_commitQueues;
    }

    [[nodiscard]] WlShmManager& shmManager() noexcept
    {
        return m_shmManager;
    }

    [[nodiscard]] WlOutputManager& outputManager() noexcept
    {
        return m_outputManager;
    }

    [[nodiscard]] XdgShellGlobal& xdgShell() noexcept
    {
        return m_xdgShell;
    }

    [[nodiscard]] SlotMap<OutputId, OutputHot, OutputCold>& outputs() noexcept
    {
        return m_outputs;
    }

    [[nodiscard]] const SlotMap<OutputId, OutputHot, OutputCold>& outputs() const noexcept
    {
        return m_outputs;
    }

    [[nodiscard]] SlotMap<SurfaceId, SurfaceHot, SurfaceCold>& surfaces() noexcept
    {
        return m_surfaces;
    }

    [[nodiscard]] const SlotMap<SurfaceId, SurfaceHot, SurfaceCold>& surfaces() const noexcept
    {
        return m_surfaces;
    }

    [[nodiscard]] SlotMap<SubsurfaceId, SubsurfaceHot, SubsurfaceCold>& subsurfaces() noexcept
    {
        return m_subsurfaces;
    }

    [[nodiscard]] SlotMap<BufferId, BufferHot, BufferCold>& buffers() noexcept
    {
        return m_buffers;
    }

    [[nodiscard]] const SlotMap<BufferId, BufferHot, BufferCold>& buffers() const noexcept
    {
        return m_buffers;
    }

    [[nodiscard]] SlotMap<FrameCallbackId, FrameCallbackHot, FrameCallbackCold>& frameCallbacks() noexcept
    {
        return m_frameCallbacks;
    }

    [[nodiscard]] SlotMap<RegionId, RegionHot, RegionCold>& regions() noexcept
    {
        return m_regions;
    }

    [[nodiscard]] SlotMap<XdgPositionerId, XdgPositionerHot, XdgPositionerCold>& xdgPositioners() noexcept
    {
        return m_xdgPositioners;
    }

    [[nodiscard]] SlotMap<XdgSurfaceId, XdgSurfaceHot, XdgSurfaceCold>& xdgSurfaces() noexcept
    {
        return m_xdgSurfaces;
    }

    [[nodiscard]] SlotMap<XdgToplevelId, XdgToplevelHot, XdgToplevelCold>& xdgToplevels() noexcept
    {
        return m_xdgToplevels;
    }

    [[nodiscard]] const SlotMap<XdgToplevelId, XdgToplevelHot, XdgToplevelCold>& xdgToplevels() const noexcept
    {
        return m_xdgToplevels;
    }

    [[nodiscard]] SlotMap<XdgPopupId, XdgPopupHot, XdgPopupCold>& xdgPopups() noexcept
    {
        return m_xdgPopups;
    }

    [[nodiscard]] SlotMap<ViewId, ViewHot, ViewCold>& views() noexcept
    {
        return m_views;
    }

    [[nodiscard]] const SlotMap<ViewId, ViewHot, ViewCold>& views() const noexcept
    {
        return m_views;
    }

    [[nodiscard]] std::size_t lastFlattenedDrawCount() const noexcept
    {
        return m_lastFlattenedDrawCount;
    }

    [[nodiscard]] std::size_t pendingFrameCallbackCount() const noexcept
    {
        return m_pendingFrameCallbacks.size();
    }

private:
    struct BufferDestroyNode
    {
        wl_listener listener{};
        Compositor* compositor = nullptr;
        wl_resource* resource = nullptr;
        BufferId id;
    };

    static void handleBufferDestroyed(wl_listener* listener, void* data);
    static bool filterGlobal(const wl_client* client, const wl_global* global, void* data);
    /// The workspace and the tag view of all outputs and of each one. An action compares it to tell what it changed.
    struct ShownState
    {
        WorkspaceId workspace;
        std::uint64_t tags = 0;
        std::vector<std::pair<WorkspaceId, std::uint64_t>> outputs;
        bool operator==(const ShownState&) const = default;
    };
    struct ViewPlace
    {
        WorkspaceId workspace;
        OutputId output;
        bool isPinned = false;
        bool operator==(const ViewPlace&) const = default;
    };
    [[nodiscard]] ShownState shownState() const;
    [[nodiscard]] ViewPlace viewPlace(ViewId view) const;
    [[nodiscard]] std::expected<bool, BindActionError> runBindAction(const ParsedBindAction& action);
    [[nodiscard]] std::expected<bool, BindActionError> runWindowAction(BindActionVerb verb, ViewId view);
    [[nodiscard]] std::expected<bool, BindActionError> runLayoutModeAction(std::string_view argument);
    static void handleBindAction(void* userData, std::string_view action);

    /// The nodes that a hit test looks at. See NodeFlags::InFrontOfLayer.
    enum class HitPart : std::uint8_t {
        All,
        Front,
        BehindFront
    };
    [[nodiscard]] SurfaceId hitTestNodeReverse(NodeId nodeId, std::int64_t originX, std::int64_t originY,
                                               double globalX, double globalY, double screenX, double screenY,
                                               ViewId currentView, std::uint32_t depth, double& outLocalX,
                                               double& outLocalY, ViewId* outView, ViewId excludeView = {},
                                               HitPart part = HitPart::All) const noexcept;
    /// Without @p mayMoveFocus, focus-follows-mouse gives the window under the pointer no focus.
    void updatePointerFocusAt(double globalX, double globalY, std::uint32_t timeMs, bool sendMotion,
                              bool mayMoveFocus = true);
    /// False during a gesture that opens or closes the overview: an overlay that takes the pointer ends a gesture, and
    /// the controls of the overview come below the pointer. Also false while the session is locked.
    [[nodiscard]] bool overlaysTakePointer() const noexcept;
    void updatePointerAfterGrabOrUnlock(std::uint32_t timeMs, bool mayMoveFocus = true);
    /// The overview, the cube or the 3D overview changed what is below the pointer. The window with the focus keeps it
    /// until the next motion or press, also when the user releases a button that was down.
    void updatePointerAfterOverview();
    void recordPointerActivityForCursor(std::uint64_t nowNs, double dx, double dy);
    void updateShakeToFind(std::uint64_t nowNs, double dx, double dy);
    /// @p byMotion is false when the pointer rests and the windows under it changed.
    void applyDeferredFocusTarget(ViewId target, bool clearFocus, bool byMotion);
    [[nodiscard]] bool isModifierEvdevKeycode(std::uint32_t evdevKeycode) const noexcept;
    [[nodiscard]] bool shouldAllowActivation(SurfaceId targetSurface, SurfaceId sourceSurface, bool isNewView,
                                             bool byUserAction) const noexcept;
    [[nodiscard]] double outputScaleAtPointer() const noexcept;
    void resolveDefaultCursorMetrics(std::uint32_t shape, std::int32_t& outW, std::int32_t& outH, std::int32_t& outHotX,
                                     std::int32_t& outHotY, std::uint64_t& outSpriteSerial) noexcept;
    void updateAccessibilityZoomForPointer(double globalX, double globalY, bool notify = true) noexcept;
    void notifyAccessibilityChanged() noexcept;
    void clampPointerToOutputs(double& globalX, double& globalY) const noexcept;
    /// Where the keyboard goes when the active view changes.
    enum class KeyboardMove : std::uint8_t {
        ToView,
        /// A layer surface that has the keyboard keeps it, because the user works there and did not ask for the view.
        StaysOnLayer,
    };
    void focusView(ViewId viewId, KeyboardMove move);
    /// A valid @p heir, a window that the user can see, comes first. Without a window, a layer surface that has the
    /// keyboard always keeps it.
    void focusTopmostMappedView(ViewId heir = {}, KeyboardMove move = KeyboardMove::StaysOnLayer);
    void sendToplevelActivation(XdgToplevelId toplevelId, bool activated);
    /// Tell a window that it is active or no longer active. During a session lock, the unlock does it.
    void sendViewActivation(ViewId viewId, bool activated);
    /// Keep the layout group that the user types with for this view (per-window layouts only).
    void saveKeyboardLayoutOf(ViewId viewId);
    /// Change to the layout group of this view (per-window layouts only).
    void useKeyboardLayoutOf(ViewId viewId);
    /// Put the pointer on this view when the focus settings ask for it.
    void warpPointerToView(ViewId viewId);

    void applyCommittedSnapshot(SurfaceId surfaceId, SurfaceStateSnapshot&& snapshot);
    void unlockSynchronizedChildren(SurfaceId parentSurface);
    void unlockSyncCommitsForChild(SurfaceId parentSurface, SurfaceId childSurface);
    void unlockDesyncedSubtree(SurfaceId surfaceId, SurfaceId parentSurface);
    void unlockDesyncedDescendants(SurfaceId parentSurface);
    void sendPreferredOutputHints(SurfaceId surfaceId, OutputId outputId);
    void updateSurfacePrimaryOutput(SurfaceId surfaceId);
    void clearSurfaceOutputs(SurfaceId surfaceId);
    void releaseSurfaceBuffer(BufferId bufferId, bool hasExplicitRelease = false, SyncTimelineId releaseTimeline = {},
                              std::uint64_t releasePoint = 0, std::vector<FrameCallbackId> releaseCallbacks = {});
    void finalizeDestroyedBuffer(BufferId id);
    void destroyFrameCallbackList(std::vector<FrameCallbackId>& callbacks);
    void fireReleaseCallbacks(std::vector<FrameCallbackId>& callbacks);
    void flushFrameCallbacks(std::uint32_t timestampMs, OutputId onlyOutput = {});
    void drainCommits();
    /// Apply the commits that wait on a surface that has no role and gets one. They belong to the time before the role.
    void applyCommitsBeforeRole(SurfaceId surfaceId);
    /// As above for a new role object of an xdg_surface, which needs a configure of its own.
    void resetXdgSurfaceBeforeRole(XdgSurfaceId id);
    void syncViewVisibility(ViewId viewId);
    void prepareViewStableIdForMap(ViewId viewId);
    /// Asks placement for the geometry of a view before its first configure. Empty when the client chooses.
    [[nodiscard]] RectI openingGeometryFor(ViewId viewId);
    /// Gives a view that just mapped the focus when no view has it. Otherwise the client can ask for it once per map.
    void offerFocusToNewView(ViewId viewId);
    /// Handles the activation requests that came before the view mapped.
    void applyActivationsBeforeMap(ViewId viewId);
    /// Returns true if the view mapped a short time ago, and had no focus and no activation request since.
    [[nodiscard]] bool awaitsFirstActivation(const ViewHot& view) const noexcept;
    bool syncToplevelDialogFloating(XdgToplevelId toplevelId);
    /// The geometry that maximized or fullscreen gives the view on its output, empty without an output.
    [[nodiscard]] RectI maximizedGeometryFor(ViewId viewId) const noexcept;
    [[nodiscard]] RectI fullscreenGeometryFor(ViewId viewId) const noexcept;
    /// Gives the tab that shows now the place of its group. A maximized or fullscreen tab has the area of its state
    /// on the output of the group. Without a place of the group, the tab keeps its own. The tab also takes the
    /// workspace of the group.
    void placeShownTab(ViewId viewId, RectI groupGeometry, OutputId groupOutput, WorkspaceId groupWorkspace,
                       bool skipAnimation);
    /// Places a toplevel that asked for maximized or fullscreen before its initial commit, and returns the
    /// geometry of its initial configure: that of the state, or empty (0x0) to let the client choose.
    [[nodiscard]] RectI placeToplevelForInitialState(XdgToplevelId toplevelId);
    /// Sets the geometry of a view that has not mapped, with no configure or damage. isStateGeometry says whether
    /// the geometry belongs to maximized or fullscreen.
    void placeUnmappedView(ViewHot& vh, const RectI& target, bool isStateGeometry);
    /// xdg-shell: an unmapped toplevel discards its state and returns to the state it had right after
    /// get_toplevel. The view goes back to its geometry from before the state, or is placed at the next map.
    void discardToplevelState(XdgToplevelId toplevelId);
    /// An xdg toplevel whose initial configure has not gone out. Its client states are only flags until then.
    [[nodiscard]] bool isBeforeInitialConfigure(const ViewHot& vh) const noexcept;
    /// The client did not map the view yet, and nothing gave the view a geometry. The client chooses the size, and the
    /// placement at map chooses the position on the output of the view.
    [[nodiscard]] bool hasNoSizeYet(const ViewHot& vh) const noexcept;
    /// Puts a view with no size yet inside its output when it maps.
    void fitAtMapOnChosenOutput(ViewHot& vh);
    /// unset_maximized or unset_fullscreen before the initial configure. A state that the compositor already
    /// applied (IPC, a script) ends as setViewMaximized/setViewFullscreen end it, so its geometry goes too.
    void unsetToplevelStateBeforeConfigure(XdgToplevelId toplevelId, bool fullscreen);
    /// Sends a 0x0 configure for a toplevel that leaves a state with no size of its own to go back to, and
    /// fits the size that the client then chooses into the usable area.
    void letClientChooseSize(ViewHot& vh);
    /// The enabled output that holds the center of the rectangle, else the fallback.
    [[nodiscard]] OutputId enabledOutputAt(const RectI& rect, OutputId fallback) const noexcept;
    /// Moves the view to the output and to a workspace of that output. Returns true when the workspace changed.
    bool assignViewOutput(ViewId viewId, OutputId outputId);
    void setViewContentClipped(ViewHot& vh, bool clipped);
    /// True when the frame of the committed content of @p vh fits its geometry. The frame is the window
    /// geometry of an xdg surface, else the surface.
    [[nodiscard]] bool committedFrameFits(const ViewHot& vh) const noexcept;
    [[nodiscard]] RectI viewWindowGeometry(const ViewHot& vh) const noexcept;
    /// Applies the window geometry of a commit of @p xdgSurfaceId: the effective geometry, the surface origin
    /// of a toplevel, and the position of a popup and of the popups that it parents. Returns true when the
    /// effective geometry or the bounds of the surface tree changed.
    bool applyXdgWindowGeometry(XdgSurfaceId xdgSurfaceId);
    /// Applies the window geometry of the xdg surface at the root of the tree of @p surfaceId, and the frame size
    /// of its view, after a change of a subsurface in that tree.
    void refreshTreeWindowGeometry(SurfaceId surfaceId);
    /// The surface at the root of the subsurface tree of @p surfaceId.
    [[nodiscard]] SurfaceId rootSurfaceOf(SurfaceId surfaceId) const noexcept;
    /// Sets the output of a view to the output with the most of its frame, and moves it to the workspaces of that
    /// output when it changed.
    void syncViewOutputToFrame(ViewId viewId);
    /// syncViewOutputToFrame() for a frame that the client sized, or also moved when @p moved is true. A tiled,
    /// maximized or fullscreen view keeps its output while a part of its frame is on it. A tile that did not move
    /// always does.
    void syncViewOutputToClientFrame(ViewId viewId, bool moved);
    /// Reconciles the workspaces of a view whose output changed from @p prevOutput to its frame's output.
    void finishViewOutputChange(ViewId viewId, OutputId prevOutput);
    /// The first step of finishViewOutputChange(): moves the view to the workspaces of its new output. Returns
    /// whether its workspaces changed.
    bool reconcileViewOutputWorkspaces(ViewId viewId, OutputId prevOutput);
    /// The second step of finishViewOutputChange(): tells the observers that the output of the view changed.
    void notifyViewOutputChange(ViewId viewId, OutputId prevOutput, bool wsChanged);
    /// Calls @p visit(surface, hot, x, y) for each mapped subsurface in the tree of @p surfaceId, with its position
    /// relative to that surface. Defined in compositor.cpp, the only file that calls it.
    template<typename Visit>
    void forEachMappedSubsurface(SurfaceId surfaceId, Visit&& visit) const;
    /// The surface tree of @p surfaceId moved: updates the outputs and text input popups of all its surfaces.
    void syncSurfaceTreeMoved(SurfaceId surfaceId);
    /// Sends a configure when the tiled states that the client last got differ from those of its view.
    void syncViewTiledStates(ViewId viewId);
    /// Holds the tiled-state send of a view while a configure that carries the states follows in the same call.
    /// Each hold needs one release, and a view can be held more than once (see m_tiledStatesHeld).
    void holdTiledStates(ViewId viewId);
    void releaseTiledStates(ViewId viewId);
    [[nodiscard]] bool tiledStatesHeld(ViewId viewId) const noexcept;
    /// The rest rectangle of the wobbly mesh of @p viewId (global logical).
    [[nodiscard]] RectI wobblyMeshRect(ViewId viewId) const noexcept;
    /// True if the shown clips of the parents of @p node, up to its view, contain a point without the mesh.
    [[nodiscard]] bool isInClips(NodeId node, double globalX, double globalY) const noexcept;
    /// Ends the wobble of @p viewId, and damages where the window was and where it is now.
    void removeWobblyMesh(ViewId viewId);
    void removeAllWobblyMeshes();
    /// A morph and a wobbly mesh show a window at another place than its geometry.
    void syncDrawnElsewhere(ViewId viewId);
    /// Narrows the source of @p item, a draw of the whole surface of @p vh, to the frame (the window geometry).
    void cropSurfaceQuadToFrame(QuadDrawItem& item, const ViewHot& vh, const SurfaceHot& sh) const noexcept;
    /// Places the surface of @p popupId so that its window geometry is at the position of the positioner,
    /// which is relative to the window geometry of its parent.
    void syncXdgPopupPosition(XdgPopupId popupId);
    /// The area for @p popup, relative to its parent. It has no value while no window or panel shows the popup.
    [[nodiscard]] std::optional<RectI> areaForPopup(const XdgPopupHot& popup) const;
    /// Places the popups of a reactive positioner again after a move of the parent or a change of its screen.
    void syncReactivePopups();
    /// End the crop of @p vh when no commit of its surface is queued and the committed content
    /// fits its geometry. Otherwise the crop stays and clips to the geometry as it is now.
    void endCropIfContentFits(ViewHot& vh);
    void dispatchInteractiveResizeGeometry(const RectI& geometry);
    [[nodiscard]] bool isSurfaceAboveViewDecoration(SurfaceId hitSurf, ViewId hitView, ViewId decView) const noexcept;
    void startLayoutCrossfadeIfEligible(ViewId viewId, const RectI& oldGeom, const RectI& newGeom,
                                        const std::array<std::int32_t, 2>& shownBy);
    void beginWobblyGrabIfEnabled(ViewId viewId, double pointerX, double pointerY);
    void updateWobblyTargetIfActive(ViewId viewId);
    void endWobblyGrabIfActive(ViewId viewId);
    void initSceneLayers();
    void syncLockBackdrops();
    [[nodiscard]] NodeId layerRootNode(std::uint32_t layer) const noexcept;
    [[nodiscard]] SurfaceId exclusiveLayerKeyboardTarget() const noexcept;
    /// Gives the keyboard to a layer surface, as a click on it does. False when it takes none or may not have it.
    bool focusLayerSurface(SurfaceId surface);
    /// True when a layer surface has the keyboard and a window can take it, so not with an exclusive one.
    [[nodiscard]] bool layerGivesKeyboardBack() const noexcept;
    /// True when a background or bottom layer surface has the keyboard.
    [[nodiscard]] bool desktopHasKeyboard() const noexcept;
    /// True when that surface is on an output that a fullscreen view covers.
    [[nodiscard]] bool isDesktopWithKeyboardCovered() const noexcept;
    /// True when @p surface is a layer surface that takes the keyboard and that no fullscreen view covers.
    [[nodiscard]] bool layerCanHoldKeyboard(SurfaceId surface) const noexcept;
    /// Gives the keyboard to @p surface, and remembers the layer surface that had it.
    void moveKeyboardToLayer(SurfaceId surface);
    /// Gives the keyboard to the latest layer surface that had it before. False when there is none, or when a
    /// fullscreen view covers it.
    bool giveKeyboardToEarlierLayer();
    /// Takes the surfaces out of @p surfaces that are gone or that take no keyboard any more.
    void forgetLayersWithoutKeyboard(std::vector<SurfaceId>& surfaces) const;
    void updateLayerKeyboardFocus();
    /// Hide each top-layer surface on an output that a fullscreen view covers, and show it again after.
    /// @p mayMoveFocus as in updatePointerFocusAt().
    void syncTopLayerFullscreenVisibility(bool mayMoveFocus = true);
    /// Puts a menu of a background or bottom layer surface in front of the windows, but not on an output with a
    /// fullscreen window. True if the menu changed its place.
    bool syncDesktopMenu(XdgPopupId popupId);
    /// True for a node of a menu that syncDesktopMenu() put in front of the windows.
    [[nodiscard]] bool isDesktopMenuNode(NodeId node) const noexcept;
    /// Puts the desktop menus on @p oh below the entries @p above, for a frame that draws each layer by itself.
    void insertDesktopMenus(const OutputHot& oh, std::pmr::vector<DrawListEntry>& above) const;
    /// True when the surface shows and takes the keyboard, "on demand" or "exclusive".
    [[nodiscard]] bool canLayerHaveKeyboard(LayerSurfaceId id) const noexcept;
    /// While the session is locked: finds a new claim, and forgets each surface that takes no keyboard any more.
    void updateLayerKeyboardAfterUnlock();
    /// Marks that a view closes or hides, until the end of the scope. The compositor, the placement engine or a plugin
    /// can choose the next view then, also when the view was not the active one. The next view did not ask for the
    /// keyboard, so a layer surface that has it keeps it, and one that waits for the unlock still gets it.
    class ViewReplacement
    {
    public:
        ViewReplacement(Compositor& compositor, bool replaces) noexcept
            : m_compositor(compositor)
            , m_before(std::exchange(compositor.m_replacesView, compositor.m_replacesView || replaces))
        {
        }
        ~ViewReplacement()
        {
            m_compositor.m_replacesView = m_before;
        }
        ViewReplacement(const ViewReplacement&) = delete;
        ViewReplacement& operator=(const ViewReplacement&) = delete;

    private:
        Compositor& m_compositor;
        const bool m_before;
    };
    void giveKeyboardBackToLayer();
    /// The user still holds keys of the password at the unlock. No client gets a key event for them.
    void hideHeldKeys();
    void focusLockSurface();
    void retireSessionLockSurfaces();
    void updateInteractiveGrabMotion(double globalX, double globalY);
    bool tryCompleteLayoutTransaction(std::uint64_t nowNs);
    [[nodiscard]] bool hasAdjacentOutput(OutputId outputId, std::uint32_t edge) const noexcept;
    [[nodiscard]] bool hasOutputAbove(OutputId outputId) const noexcept;
    bool clampMappedViewToOutputUsableArea(ViewId viewId);

    /// The layers of the windows, from the back to the front. They are those of KWin, and New. A window comes to the
    /// front of its own layer only. A dialog is in the layer of its parent, or in its own one when that is higher.
    enum class StackLayer : std::uint8_t {
        Below,
        Normal,
        Above,
        ActiveFullscreen, ///< See isActiveFullscreen()
        New ///< See isNewOverFullscreen()
    };
    /// An X11 client can make a ring of parents.
    static constexpr int MaxParentDepth = 16;
    /// The window that the dialog @p id belongs to.
    [[nodiscard]] ViewId parentViewOf(ViewId id) const noexcept;
    /// True when @p id is a dialog of @p owner, or a dialog of such a dialog.
    [[nodiscard]] bool isDialogOf(ViewId id, ViewId owner) const noexcept;
    /// A fullscreen window covers the windows that stay above while it is active. That is also while its dialog is
    /// active, and while the active window is on another output.
    [[nodiscard]] bool isActiveFullscreen(ViewId id) const noexcept;
    /// @p id, or the window that it is a dialog of, when that one is fullscreen.
    [[nodiscard]] ViewId fullscreenViewOf(ViewId id) const noexcept;
    /// A window that opens over a fullscreen window without the focus stays in front of it, or the user would not see
    /// it. This ends that, when @p id is the fullscreen window or its dialog. It is for an act of the user, see
    /// UserAct.
    void coverNewViews(ViewId id);
    /// A window covers all others when it becomes fullscreen, and when it goes to another output or workspace. A window
    /// that leaves the place where it opened is no longer new.
    void syncNewViews();
    void syncFullscreenOutputs();
    /// Gives the views the crops of placement. A view in a move or a resize and a fullscreen view have none.
    bool syncViewCrop(ViewId id);
    void syncViewCrops();
    /// Puts the windows that are new for the fullscreen window of @p id behind it in the raise order again, when a
    /// program raised it. They stay in front when another window gets the focus.
    void keepNewViewsRaised(ViewId id);
    /// True when @p id opened after each active fullscreen window of its output covered the others.
    [[nodiscard]] bool isNewOverFullscreen(ViewId id) const noexcept;
    [[nodiscard]] StackLayer stackLayerOf(ViewId id) const noexcept;
    /// Make the stacking order again after a change of a layer or of the raise order.
    void restackViews();
    /// Put a new view into the stacking order. Its node is on top of the scene already.
    void stackNewView(ViewId id);
    void unstackView(ViewId id);
    void clampMappedViewsToOutputUsableArea(OutputId outputId);
    /// What the tab indicator takes from the frame of @p vh at its edge: the window of a tab group with no title bar
    /// for the tabs. 0 for each other window.
    [[nodiscard]] std::int32_t tabIndicatorInset(const ViewHot& vh) const noexcept;
    /// The frames of a tab, which stay when its insets change.
    struct TabFrames
    {
        RectI place; ///< Frame of the place, without a maximized or fullscreen state
        RectI waitingArea; ///< Frame that an open layout gives a maximized tab, or empty
    };
    [[nodiscard]] TabFrames tabFrames(ViewId viewId) const noexcept;
    /// Output and workspace of a tab, including any waiting layout that moves it to another output.
    struct TabPlace
    {
        OutputId output;
        WorkspaceId workspace;
    };
    [[nodiscard]] TabPlace tabPlace(ViewId viewId) const noexcept;
    /// Frame of the tab @p viewId with the content @p own. It has the size of ViewHot::tabWidth and tabHeight when
    /// @p own belongs to it, and the size from placeFrame() when not.
    [[nodiscard]] RectI tabFrameOf(ViewId viewId, const RectI& own) const noexcept;
    /// Puts the content of a tab into its frames after its insets changed. A maximized tab fills its area again, and a
    /// fullscreen one gets only the new place that it returns to. An open layout keeps its other targets.
    void fitTabToFrame(ViewId viewId, const TabFrames& frames, bool skipAnimation = false);
    /// The group gives the tab @p viewId this frame.
    void keepTabFrameSize(ViewId viewId, const RectI& frame) noexcept;
    /// The compositor is about to give the tab @p viewId the content @p requested. A size that does not belong to the
    /// place of now chooses a new place.
    void requestTabSize(ViewId viewId, const RectI& requested) noexcept;
    /// The client committed a size, which is now in the geometry of the view. @p acknowledged is true when the commit
    /// has an acknowledgement, and @p drew when it has a buffer or a new window geometry.
    void takeTabSize(ViewId viewId, bool acknowledged, bool drew) noexcept;
    /// The X11 tab @p viewId has the content @p content now. An X11 window takes each size at once, so the next other
    /// size is the choice of its client.
    void settleXwaylandTab(ViewId viewId, const RectI& content) noexcept;
    /// Size to ask the client for, so that the tab has its place: without the strip and without the limits of the
    /// client. Empty without a group.
    [[nodiscard]] RectI askedTabContent(const ViewHot& vh) const noexcept;
    /// The geometry that @p viewId gets at @p place. An X11 window takes each size, so its limits apply here, and never
    /// in a place that is stored. A Wayland client keeps its own limits.
    [[nodiscard]] RectI limitTabContent(ViewId viewId, const RectI& place) const noexcept;
    /// The view gets the content place @p place. A tab stores it without limits. Returns the geometry to ask for.
    [[nodiscard]] RectI takeTabPlace(ViewId viewId, const RectI& place) noexcept;
    /// The place that an open layout gives @p viewId, or empty. A tab stores it, because a state ends the wait.
    [[nodiscard]] RectI takeWaitingPlace(ViewId viewId) noexcept;
    /// The X11 client of the tab @p viewId took or asked for @p size.
    void takeXwaylandTabSize(ViewId viewId, const RectI& size) noexcept;
    /// For each side, whether the content @p own belongs to the place of the tab.
    struct TabSides
    {
        bool width = false;
        bool height = false;
    };
    [[nodiscard]] TabSides belongsToTabPlace(ViewId viewId, const RectI& own) const noexcept;
    /// What the tab indicator takes from the content of @p vh at the left or at the top.
    [[nodiscard]] ExclusiveInsets tabStrip(const ViewHot& vh) const noexcept;
    /// Record in the grab what the tab indicator takes from the content of its view.
    void keepGrabTabInsets() noexcept;
    /// The insets of @p viewId changed during its move or resize. The start of the grab follows.
    void shiftGrabStart(ViewId viewId, const RectI& from, const RectI& to) noexcept;
    [[nodiscard]] ExclusiveInsets decorationInsetsFor(const ViewHot& vh, bool tiled, bool maximized) const noexcept;
    [[nodiscard]] RectI computeInteractiveResizeRect(ViewId viewId, const ViewHot& vh, const RectI& startGeom,
                                                     std::uint32_t edges, std::int32_t dxTotal,
                                                     std::int32_t dyTotal) const noexcept;

    Display m_display;
    Scene m_scene;
    FrameArena m_frameArena;
    /// Per-call temporary scratch arena (reset after each visibility or output-plan pass).
    FrameArena m_scratchArena{1024 * 1024};
    CommitQueueManager m_commitQueues;
    LayoutTransactionManager m_layoutTransactions;

    WlCompositorGlobal m_wlCompositor;
    WlSubcompositorGlobal m_wlSubcompositor;
    WlShmManager m_shmManager;
    WlOutputManager m_outputManager;
    XdgShellGlobal m_xdgShell;
    XdgActivationGlobal m_xdgActivation;
    XdgDecorationGlobal m_xdgDecoration;
    XdgDialogGlobal m_xdgDialog;
    XdgToplevelIconGlobal m_xdgToplevelIcon;
    XdgToplevelTagGlobal m_xdgToplevelTag;
    XdgSystemBellGlobal m_xdgSystemBell;
    XdgSessionManagementGlobal m_xdgSessionManagement;
    XdgForeignGlobal m_xdgForeign;
    struct DeferredScanoutRelease
    {
        SyncTimelineId timeline;
        std::uint64_t point = 0;
    };

    struct OutputScanoutState
    {
        static constexpr std::uint8_t DebounceMax = 3;

        SurfaceId candidateSurface;
        SurfaceId feedbackSurface;
        std::uint8_t debounceCounter = 0;
        bool feedbackActive = false;
        BufferId activeScanoutBuffer;
        BufferId pendingScanoutBuffer;
        BufferId activeOverlayBuffer;
        BufferId pendingOverlayBuffer;
    };

    void updateOutputScanoutDebounce(OutputId outputId, const DirectScanoutPlan& plan);
    void clearOutputScanoutFeedback(std::uint32_t bitIndex);
    void updateSurfacePreferredTransform(SurfaceId surfaceId, std::int32_t transform);
    void pinDirectScanoutBuffer(OutputId outputId, BufferId bufferId);
    void pinOverlayBuffer(OutputId outputId, BufferId bufferId);
    void unpinDirectScanoutBuffer(BufferId bufferId);
    [[nodiscard]] TabletConfig resolveTabletMapConfig(std::uint32_t tabletId, bool alreadyCalibrated,
                                                      bool libinputLeftHandedApplied) const noexcept;
    void syncTabletPadsFocusForTablet(std::uint32_t tabletId, SurfaceId surfaceId);
    [[nodiscard]] bool backendSupportsDirectScanoutAny() const noexcept;

    WlSeatGlobal m_wlSeat;
    TextInputMethodGlobal m_textInputMethod;
    WlPointerGesturesGlobal m_wlPointerGestures;
    WlTabletV2Global m_wlTabletV2;
    WlDmabufGlobal m_wlDmabuf;
    WlSyncObjGlobal m_wlSyncObj;
    WlFifoGlobal m_wlFifo;
    WlCommitTimingGlobal m_wlCommitTiming;
    WlPresentationGlobal m_wlPresentation;
    WlAlphaModifierGlobal m_wlAlphaModifier;
    WlViewporterGlobal m_wlViewporter;
    WlFractionalScaleGlobal m_wlFractionalScale;
    WlSinglePixelBufferGlobal m_wlSinglePixelBuffer;
    WlContentTypeGlobal m_wlContentType;
    ExtBackgroundEffectGlobal m_extBackgroundEffect;
    ExtImageCopyCaptureGlobal m_extImageCopyCapture;
    WpColorManagementGlobal m_wpColorManagement;
    WpColorRepresentationGlobal m_wpColorRepresentation;
    WpPointerWarpGlobal m_wpPointerWarp;
    WpTearingControlGlobal m_wpTearingControl;
    WlSecurityContextGlobal m_wlSecurityContext;
    ExtIdleGlobal m_extIdle;
    WlrLayerShellGlobal m_wlrLayerShell;
    ExtSessionLockGlobal m_extSessionLock;
    WlDataDeviceGlobal m_wlDataDevice;
    ForeignToplevelGlobal m_foreignToplevel;
    ExtWorkspaceGlobal m_extWorkspace;
    WlrOutputManagementGlobal m_wlrOutputManagement;
    WlrOutputPowerGlobal m_wlrOutputPower;
    WlrGammaControlGlobal m_wlrGammaControl;
    XwaylandShellGlobal m_xwaylandShell;
    [[nodiscard]] std::optional<StoredOutputEntry> currentOutputEntry(OutputId id) const;
    /// Let the host replace its values in @p entries, and keep one output on.
    void applyHostToStoredEntries(std::vector<StoredOutputEntry>& entries) const;
    /// Ask the hardware for @p entries. The outputs that have their values already are left out.
    [[nodiscard]] bool commitStoredEntries(std::span<const StoredOutputEntry> entries, bool commit = true);
    /// Give the outputs the values of @p entries, which the hardware has already.
    void applyStoredEntries(std::span<const StoredOutputEntry> entries);
    void reportStoredProblem(std::string_view name, StoredOutputProblem problem) const;
    /// The present state of each output
    [[nodiscard]] std::vector<OutputState> outputStates() const;
    /// The state of each output with @p changes
    [[nodiscard]] std::expected<std::vector<OutputState>, OutputChangeProblem>
    planOutputChanges(std::span<const OutputChange> changes) const;
    /// Give the hardware the states that differ from the present ones.
    [[nodiscard]] bool commitOutputStates(std::span<const OutputState> states, bool commit);
    /// Give the outputs the states that the hardware has already. The result is the outputs that refused HDR.
    std::vector<OutputId> takeOutputStates(std::span<const OutputState> states);
    /// Go to @p target as far as the hardware allows it. The result is what the outputs have then.
    [[nodiscard]] std::vector<OutputState> restoreOutputStates(std::vector<OutputState> target);
    /// VRR, HDR, SDR brightness and the primary output of @p entries
    void applyKeptOutputValues(std::span<const StoredOutputEntry> entries);
    void rememberKeptOutputValues(const KeptOutputValues& values);
    [[nodiscard]] KeptOutputValues keptOutputValues(OutputId id) const;
    /// The HDR state that the output gets when it goes on, or nothing when it keeps the present one.
    [[nodiscard]] std::optional<bool> dueOutputHdr(OutputId id) const;
    std::vector<KeptOutputValues> m_keptOutputValues;
    std::optional<UnconfirmedOutputChanges> m_unconfirmedOutputs;
    /// Turn on as many outputs of @p entries as the hardware takes, when all are off and it refused @p entries. The
    /// entries get the modes that are in use. Returns false when no output is on.
    [[nodiscard]] bool turnOnWithOtherModes(std::vector<StoredOutputEntry>& entries);

    OutputConfigStore m_outputConfigStore;
    InputManager m_input;
    GlobalShortcutRegistry m_globalShortcuts;

    ImageCaptureHooks m_imageCaptureHooks;
    DisplayPolicyObserver m_displayPolicyObserver;
    AccessibilityObserver m_accessibilityObserver;
    std::array<StateObserver, kStatePartCount> m_stateObservers{};
    std::uint64_t m_fullscreenOutputBits = 0; ///< The outputs of the last StatePart::FullscreenOutputs
    ScriptingObserver m_scriptingObserver;
    BindActionHooks m_bindActionHooks;
    AccessibilityState m_accessibility{};
    VrrMode m_vrrMode = VrrMode::Off;
    bool m_allowTearing = false;
    bool m_globalHdrEnabled = false;
    float m_globalSdrBrightnessNits = kDefaultSdrBrightnessNits;
    ColorImageDescription m_fallbackSdrColorDesc = makeDefaultSdrImageDescription(kDefaultSdrBrightnessNits, 1);

    std::unique_ptr<IBackend> m_backend;

    SlotMap<OutputId, OutputHot, OutputCold> m_outputs;
    SlotMap<WorkspaceId, WorkspaceHot, WorkspaceCold> m_workspaces;
    SlotMap<SurfaceId, SurfaceHot, SurfaceCold> m_surfaces;
    SlotMap<SubsurfaceId, SubsurfaceHot, SubsurfaceCold> m_subsurfaces;
    SlotMap<BufferId, BufferHot, BufferCold> m_buffers;
    SlotMap<FrameCallbackId, FrameCallbackHot, FrameCallbackCold> m_frameCallbacks;
    SlotMap<SyncTimelineId, SyncTimelineHot, SyncTimelineCold> m_syncTimelines;
    SlotMap<PresentationFeedbackId, PresentationFeedbackHot, PresentationFeedbackCold> m_presentationFeedbacks;
    SlotMap<RegionId, RegionHot, RegionCold> m_regions;
    SlotMap<XdgPositionerId, XdgPositionerHot, XdgPositionerCold> m_xdgPositioners;
    SlotMap<XdgSurfaceId, XdgSurfaceHot, XdgSurfaceCold> m_xdgSurfaces;
    SlotMap<XdgToplevelId, XdgToplevelHot, XdgToplevelCold> m_xdgToplevels;
    SlotMap<XdgPopupId, XdgPopupHot, XdgPopupCold> m_xdgPopups;
    SlotMap<LayerSurfaceId, LayerSurfaceHot, LayerSurfaceCold> m_layerSurfaces;
    SlotMap<SessionLockSurfaceId, SessionLockSurfaceHot, SessionLockSurfaceCold> m_sessionLockSurfaces;
    SlotMap<ViewId, ViewHot, ViewCold> m_views;
    SlotMap<TabGroupId, TabGroupHot, TabGroupCold> m_tabGroups;

    NodeId m_layerBackground;
    NodeId m_layerBottom;
    NodeId m_layerWindows;
    NodeId m_layerTop;
    NodeId m_layerOverlay;
    NodeId m_layerLock;
    NodeId m_lockBackdropContainer;
    bool m_sessionLocked = false;
    /// The layer surfaces that get the keyboard at the unlock. Another view that becomes active ends both, but not the
    /// claim of a surface that is still "exclusive". See ViewReplacement for the exception.
    struct LayerKeyboardAfterUnlock
    {
        /// It had the keyboard before the lock.
        LayerSurfaceId before;
        /// The last one that took the keyboard with "exclusive" during the lock. It goes first, also when it is
        /// "on demand" by now.
        LayerSurfaceId claim;
        /// The layer surfaces that get the keyboard after `before`, see InputManager::keyboardReturns(). A question of
        /// the desktop can hide during the lock, and then the desktop gets the keyboard at the unlock.
        std::vector<SurfaceId> earlier;
    };
    LayerKeyboardAfterUnlock m_layerKeyboardAfterUnlock;
    bool m_shuttingDown = false;
    /// Views that get no tiled-state configure yet, because a configure that carries the states follows in the same
    /// call. A view can be held more than once (nested calls).
    std::vector<ViewId> m_tiledStatesHeld;

    std::unordered_map<wl_resource*, BufferId> m_bufferResourceMap;
    std::unordered_map<BufferId, std::unique_ptr<BufferDestroyNode>> m_bufferDestroyNodes;
    std::vector<ViewId> m_stackingOrder;
    std::vector<ViewId> m_raiseOrder; ///< See raiseOrder()
    std::uint64_t m_stackSerial = 0; ///< See ViewHot::mapSerial
    std::vector<ViewId> m_restackFullscreen; ///< The active fullscreen windows that show, for isNewOverFullscreen()
    std::vector<StackLayer> m_restackLayers; ///< The layers of m_raiseOrder
    std::vector<ViewId> m_restackScratch;
    ViewId m_activatedView;
    /// The windows in the order of their last focus, the latest one first.
    std::vector<ViewId> m_focusHistory;
    WindowSwitch m_windowSwitch;
    [[nodiscard]] bool canSwitchTo(ViewId viewId) const;
    /// The tab @p leaving leaves its group. The next tab gets the minimized state of the group while it is still
    /// hidden, so nothing shows or moves. A hidden tab can have an old minimized state, which ends here.
    void passMinimizedState(ViewId leaving);
    void handleWindowSwitchKey(std::uint32_t evdevKeycode, std::uint32_t mods, std::uint64_t nowNs);
    void windowSwitchChanged();
    [[nodiscard]] bool canTakeFocus(ViewId viewId) const;
    /// The window that gets the focus for @p viewId: the last one in the chain of its open modal dialogs, or the window
    /// itself. A dialog that the user cannot see does not count.
    [[nodiscard]] ViewId focusTargetOf(ViewId viewId) const;
    /// As focusTargetOf(), also for a window that is minimized.
    [[nodiscard]] ViewId lastModalDialogOf(ViewId viewId) const;
    /// True when the focus can go to the window and not to a dialog of it.
    [[nodiscard]] bool canKeepFocus(ViewId viewId) const;
    [[nodiscard]] bool isModalView(ViewId viewId) const;
    /// The window of the modal dialog @p closing, which gets the focus back.
    [[nodiscard]] ViewId focusHeirOf(ViewId closing) const;
    /// The windows that the active modal dialog blocks no longer ask for attention. The user is there with the dialog.
    void answerBlockedWindows();
    /// Move the active window one workspace forward or back, and go there with it.
    void moveActiveViewToAdjacentWorkspace(WorkspaceDirection direction);
    ViewId m_unmappingXwaylandView;
    std::vector<WorkspaceId> m_workspaceOrder;
    std::vector<FrameCallbackId> m_pendingFrameCallbacks;
    bool m_frameCallbacksDeferredForTick = false; ///< The last full flush kept a callback for a tick of its output
    std::vector<FrameCallbackId> m_flushCallbacksScratch;
    std::vector<PresentationFeedbackId> m_presentedFeedbacksScratch;
    std::array<std::vector<PresentationFeedbackId>, 64> m_pendingFlipFeedbacks{};
    std::array<OutputDamageRing, 64> m_outputDamageRings{};
    std::array<OutputFrameScheduler, 64> m_outputSchedulers{};
    std::array<OutputScanoutState, 64> m_outputScanoutStates{};
    std::unordered_map<BufferId, std::vector<DeferredScanoutRelease>> m_scanoutDeferredReleases;
    std::unordered_map<BufferId, std::vector<FrameCallbackId>> m_bufferPendingReleaseCallbacks;
    std::unordered_map<std::uint32_t, std::uint32_t> m_padToTabletId;
    std::unordered_map<std::uint32_t, TabletDeviceInfo> m_tabletDevices;
    static constexpr std::size_t MaxActiveTouchPoints = 32;
    std::array<ActiveTouchPoint, MaxActiveTouchPoints> m_activeTouchPoints{};
    std::uint32_t m_activeTouchCount = 0;
    std::vector<TouchDeviceInfo> m_touchDevices;
    bool m_hostTouchCapable = false;
    OverviewTouchState m_overviewTouch{};
    void syncTouchSeatCapability();
    void cancelActiveTouches(bool cancelTouchGrabs = true);
    [[nodiscard]] const TouchDeviceInfo* findTouchDevice(std::uint32_t touchDeviceId) const noexcept;
    [[nodiscard]] bool isSessionLockSurfaceTree(SurfaceId surfaceId) const noexcept;
    void dismissGrabbedPopupsOutside(SurfaceId hitSurface);
    bool beginInteractiveMoveInternal(ViewId viewId, std::uint32_t triggerButton, double startX, double startY,
                                      bool isTouchGrab, std::int32_t touchId);
    bool beginInteractiveResizeInternal(ViewId viewId, std::uint32_t edges, std::uint32_t triggerButton, double startX,
                                        double startY, bool isTouchGrab, std::int32_t touchId);
    CompositorObserver m_observer{};
    SessionObserver m_sessionObserver{};
    SystemBellObserver m_systemBellObserver{};
    std::vector<SessionUnlockObserver> m_sessionUnlockObservers;
    OutputConfigurationObserver m_outputConfigurationObserver{};
    std::vector<OutputId> m_dueOutputConfigurations;
    bool m_storedOutputConfigDue = false;
    OutputId m_outputKeptOn;
    /// The names since the last time that the host left one on. A monitor that comes back has another ID.
    std::vector<std::string> m_outputsKeptOnTold;
    /// It is no longer kept on. When it goes off, its windows go to another output, because the user did not ask for
    /// it. With workspaces per output, they stay with their workspaces.
    OutputId m_outputToLeave;
    void leaveOutputKeptOn();
    void reportOutputKeptOn();
    EffectsObserver m_effectsObserver{};
    [[nodiscard]] float activePointerScrollFactor() const noexcept;
    std::uint64_t startMotionTrack(OutputId outputId, MotionEventKind kind, std::uint32_t durationMs,
                                   ViewId viewId = {}) noexcept;
    std::uint64_t startMotionValueTrack(OutputId outputId, MotionEventKind kind, std::uint32_t durationMs,
                                        double fromValue, double toValue, ViewId viewId = {}) noexcept;
    void animateCubeAnglesTo(float targetYawDeg, float targetPitchDeg) noexcept;
    void resetWorkspaceCubeTracks() noexcept;
    void destroyMotionTrack(std::uint64_t& trackId) noexcept;
    bool stepMotionTrack(std::uint64_t trackId, float& outProgress, bool& outActive) noexcept;
    void tickMotionClocks(std::uint64_t nowNs) noexcept;
    /// Starts the time of a motion of the morph of @p viewId, which is on @p output.
    [[nodiscard]] MorphClock startMorphClock(LayoutCrossfadeKind kind, ViewId viewId, OutputId output);
    /// Moves the target of a morph to the geometry that its view has now: something else placed the window, or the
    /// client rounded its size. What is shown goes on without a jump.
    void followMorphTarget(LayoutCrossfadeState& cf, const ViewHot& vh);
    /// Shows each strip at its place at rest at once. A pan that a touchpad still holds goes on.
    void endStripScrolls();
    /// How far a view that waits for its client is from its place in a desktop at rest on @p output. Nothing for a view
    /// that is at its geometry.
    [[nodiscard]] std::optional<std::array<std::int32_t, 2>> restShift(ViewId viewId, OutputId output) const noexcept;
    /// appendWindowDraws() for the picture of a moving desktop whose strips are at rest.
    void appendWindowAtRest(const OutputHot& oh, double scale, ViewId viewId, std::pmr::vector<DrawListEntry>& scratch,
                            OffscreenPassPlan& pass) const;
    /// How far the picture of its strip shows @p vh from its geometry.
    [[nodiscard]] std::array<std::int32_t, 2> stripShift(ViewId viewId, const ViewHot& vh) const noexcept;
    /// restShift() in the picture of a strip that moves.
    [[nodiscard]] std::optional<std::array<std::int32_t, 2>> waitingShift(ViewId viewId,
                                                                          OutputId output) const noexcept;
    /// A view that does not wait has all of the scroll, and a window that floats in place is in no strip.
    void settleStripPlaces();
    /// Steps the glide of the target of @p cf.
    void stepMorphGlide(LayoutCrossfadeState& cf, std::uint64_t nowNs) noexcept;
    /// The client of @p viewId did not acknowledge the size yet that it has to have.
    [[nodiscard]] bool owesFrameSize(ViewId viewId) const noexcept;
    /// How far the tab indicator of @p viewId moves with a morph that no pack draws.
    [[nodiscard]] std::array<std::int32_t, 2> tabIndicatorMovement(ViewId viewId) const noexcept;
    /// What buildOutputFramePlan() takes from the output. The plans that show the whole desktop in another way need it
    /// too.
    void describeOutput(OutputId outputId, const OutputHot& oh, OutputFramePlan& outPass) const noexcept;
    void appendSoftwareCursorDraw(OutputId outputId, const OutputHot& oh, OutputFramePlan& outPass) const noexcept;

    SnapshotHooks m_snapshotHooks{};
    MotionHooks m_motionHooks{};
    PlacementObserver m_placementObserver{};
    OverlayInputHooks m_overlayInputHooks{};
    struct XwaylandClientDestroyNode
    {
        Compositor* owner = nullptr;
        wl_listener listener{};
    };
    static void onXwaylandClientDestroyed(wl_listener* listener, void* data);

    XwaylandHooks m_xwaylandHooks{};
    int m_outputChangeDepth = 0;
    bool m_xwaylandOutputsPending = false;
    wl_client* m_xwaylandClient = nullptr;
    XwaylandClientDestroyNode m_xwaylandClientDestroyNode{};
    bool m_xwaylandClientDestroyHooked = false;
    double m_xwaylandScale = 1.0;
    DecorationMode m_decorationMode = DecorationMode::ServerSide;
    DecorationPalette m_decorationPalette;
    /// The color of a tab chip that is not current: glass where the scene blurs, else solid.
    [[nodiscard]] const std::array<float, 4>& chipColor() const noexcept;
    DecorationStyle m_configuredDecorationStyle;
    DecorationStyle m_decorationStyle{};
    TabIndicatorConfig m_tabIndicatorConfig{};
    ViewId m_hoveredSsdView;
    SsdButton m_hoveredSsdButton = SsdButton::None;
    ViewId m_hoveredTabView;
    std::int16_t m_hoveredTabIndex = -1;
    bool m_hoveredTabClose = false;
    ViewId m_pressedSsdView;
    SsdButton m_pressedSsdButton = SsdButton::None;
    EffectsConfig m_effectsConfig{};
    std::vector<LayerRule> m_layerRules;
    SlotMap<GhostId, GhostHot, GhostCold> m_ghosts;
    std::vector<Transform2DState> m_transform2Ds;
    std::vector<Transform3DState> m_transform3Ds;
    std::vector<ViewTransformerEntry> m_viewTransformers;
    std::uint64_t m_nextTransformerId = 1;
    void syncBuiltInViewTransformers(ViewId viewId);
    /// Damage what a layout crossfade shows now: the snapshot, the live window and what a pack can draw.
    void damageLayoutCrossfade(const LayoutCrossfadeState& cf) noexcept;
    void syncAllBuiltInViewTransformers();
    std::vector<LayoutCrossfadeState> m_layoutCrossfades;
    std::vector<WobblyMesh> m_wobblyMeshes;
    std::vector<HeldMoveState> m_heldMoves;
    std::vector<TabSwitchState> m_tabSwitches;
    std::vector<StripScrollState> m_stripScrollStates;
    std::vector<OutputId> m_changedStrips; ///< See noteStripChange()
    DesktopPeekState m_desktopPeek{};
    WorkspaceStreamState m_workspaceStream{};
    std::uint64_t m_legSeedCounter = 1;
    bool m_focusAnimationEnabled = false;
    bool m_heldMoveAnimationEnabled = false;
    bool m_animationsForcedOff = false;
    [[nodiscard]] float nextLegSeed() noexcept;
    std::uint64_t m_staticBackdropRevision = 1;
    std::array<std::uint32_t, 8> m_ssdConsumedButtons{};
    std::uint8_t m_ssdConsumedButtonCount = 0;
    bool m_focusWaitsForPointer = false; ///< See updatePointerAfterOverview()
    std::array<std::uint32_t, 16> m_overviewConsumedKeys{};
    std::uint8_t m_overviewConsumedKeyCount = 0;
    void snapOverviewAnimationToTarget();
    void resetOverviewState() noexcept;
    [[nodiscard]] bool isTopOrOverlayLayerKeyboardFocused() const noexcept;
    [[nodiscard]] bool isShortcutsInhibitedEffective() const noexcept;
    void updateOverviewHoverAt(double globalX, double globalY) noexcept;
    void clearOverviewHover() noexcept; ///< The pointer is on a surface above the overview.
    [[nodiscard]] OverviewScroll& overviewScrollOf(OutputId output);
    void revealOverviewSelection(bool animate);
    void revealOverviewSelection(OutputId output, bool animate);
    [[nodiscard]] bool isOverviewScrolling() const noexcept;
    void stepOverviewScrolls(std::uint64_t nowNs);
    void stepOverview(std::uint64_t nowNs);
    /// The large workspace of @p outputId in the overview, or an invalid id.
    [[nodiscard]] WorkspaceId overviewShownWorkspace(OutputId outputId) const;
    /// After a scroll or a layout change, a different window can be below the pointer.
    void refreshOverviewHover();
    void keepOverviewOriginals();
    bool m_overviewStepped = false;
    void clearOverviewCursor() noexcept;
    bool m_sessionLockLatchedNotified = false;
    /// The outputs whose next flip of the primary plane shows a locked frame. One bit for each output.
    std::uint64_t m_lockedFlipMask = 0;
    /// The locked frames that each output dropped, without one that it showed in between.
    std::array<std::uint8_t, 64> m_lockedFrameDiscards{};
    /// The time of the first and the last frame that failed for each output that the lock waits for.
    struct LockedFrameFailure
    {
        std::uint64_t firstNs = 0;
        std::uint64_t lastNs = 0;
    };
    std::array<LockedFrameFailure, 64> m_lockedFrameFailures{};
    /// The outputs that get another try at the unlock and when the user does something. Those of m_outputsOffByLock
    /// wait for the unlock.
    std::vector<OutputId> m_outputsToTurnOn;
    /// See onBackendHdrRefused().
    std::vector<OutputId> m_outputsRefusedHdr;
    /// Take HDR from an output that the backend shows in SDR.
    void showInSdr(OutputId id);
    std::vector<OutputId> m_outputsOffUntilInput;
    std::vector<OutputId> m_outputsOffUntilCommand;
    std::vector<OutputId> m_outputsOffByIdle;
    /// Each of them could still show the desktop, so it stays dark until the unlock, the end of a sleep, or a command
    /// that turns it on.
    std::vector<OutputId> m_outputsOffByLock;
    void forgetDarkOutput(OutputId id);
    /// An output with a picture went off or away since the last keepOneOutputLit().
    bool m_litOutputWentAway = false;
    /// Without the output that went away, the user can have only dark ones left. Turn these on.
    void keepOneOutputLit();
    void turnOutputsOnFor(std::span<const OutputId> outputs);
    /// The outputs that wait for input. While the session is locked, all dark ones except m_outputsOffByLock.
    void turnOutputsOnForInput();
    std::uint64_t m_outputsToTurnOnTriedNs = 0;
    void giveUpOnLockedFrame(OutputId outputId);
    /// Turn the outputs of m_outputsToTurnOn on. An output that does not come on stays in the list for the next try.
    void retryOutputsToTurnOn(std::uint64_t nowNs);
    bool m_pointerOverOverlay = false;
    void cancelActivePointerGestures(std::uint32_t timeMs);
    void enterPointerOverOverlay(std::uint32_t timeMs);
    [[nodiscard]] bool pointerGesturesSuppressed() const noexcept;
    InteractiveGrabState m_interactiveGrab{};
    void renumberWorkspaces() noexcept;
    bool ensurePerOutputWorkspaces();
    void damageSingleOutput(OutputId outputId) noexcept;
    void relocateViewGeometryToOutput(ViewId viewId, OutputId targetOutput);
    /// setViewGeometry() for a view that moves to another output. An open layout of the old output lets the view go.
    bool setGeometryOnNewOutput(ViewId viewId, const RectI& geometry);
    bool setViewGeometryImpl(ViewId viewId, const RectI& geometry, bool interactive, bool forceConfigure,
                             bool skipAnimation, OutputId layoutOutput, bool* outputStateNotified = nullptr);
    /// Moves a view, and the places that its states go back to, from an output that is gone to the output it has now.
    /// A place that another output shows stays, unless @p onlyNewOutput.
    void bringViewFromRemovedOutput(ViewId viewId, const RectI& removedGeometry, bool onlyNewOutput);
    /// The place of a view at the same position on @p target, inside its work area.
    [[nodiscard]] RectI placeOnOutput(ViewId viewId, const RectI& place, const RectI& sourceGeometry,
                                      const OutputHot& target) const noexcept;
    /// Gives the view @p place on @p target, or the area of its state there.
    void putViewOnOutput(ViewId viewId, const RectI& place, const OutputHot& target);
    /// A view whose output went away. It goes back when an output of that name comes, unless it was moved since.
    struct OutputReturn
    {
        ViewId view;
        std::string outputName;
        RectI outputGeometry;
        RectI placeFrame; ///< Its frame without a state, empty when it had none. A tab group changes the insets.
        OutputId refuge; ///< The output that has the view now, invalid when none was left.
        RectI refugeGeometry; ///< The output that the view had last, for a view that has none now.
        bool homeOnly = false; ///< The view is fullscreen on another output, and leaving that goes to this one.
    };
    std::vector<OutputReturn> m_outputReturns;
    bool m_isMovingViewsForOutput = false;
    std::vector<OutputId> m_appearedOutputs; ///< The outputs that the open OutputChangeScope added or enabled.
    void rememberOutputOfView(ViewId viewId, OutputId removed, const std::string& outputName,
                              const RectI& outputGeometry, bool homeOnly = false);
    void forgetOutputOfView(ViewId viewId) noexcept;
    /// A hidden tab stays where it was hidden, so it goes back to the output that the shown tab goes back to, or to
    /// none.
    void shareOutputReturn(ViewId hiddenTab, ViewId shownTab);
    void returnViewsToOutput(OutputId id);
    /// The rect at the same place of another output, made to fit there. Without a place it goes to the center.
    [[nodiscard]] static RectI rectOnOutput(const RectI& rect, const OutputHot* source,
                                            const OutputHot& target) noexcept;
    /// Moves the places that a maximized or fullscreen view goes back to, and returns the geometry of its state on
    /// the target. Empty for a view without such a state. @p source is the output that the view was on.
    [[nodiscard]] RectI moveStateToOutput(ViewId viewId, OutputId source, OutputId target);
    /// The user gave a fullscreen view a workspace of the output that it has now. With a row of workspaces for each
    /// output that is a choice of the output too, so the view and its places stay there when it leaves fullscreen.
    void keepFullscreenOutput(ViewId viewId);
    bool reconcileViewWorkspacesForOutput(ViewId viewId, OutputId outputId);
    bool m_suppressWorkspaceReconcile = false;
    [[nodiscard]] OutputId defaultWorkspaceOutput() const noexcept;
    /// The output of the keys for the layout mode: that of the active window, else the one below the pointer.
    [[nodiscard]] OutputId layoutModeOutput() const noexcept;
    /// The enabled output below the pointer, or an invalid one.
    [[nodiscard]] OutputId pointerOutput() const noexcept;
    /// The enabled output at a global point
    [[nodiscard]] OutputId outputAt(double globalX, double globalY) const noexcept;
    /// Create, rename and order the workspaces of the config. @p before has the names of the last config.
    void applyConfiguredWorkspaceNames(const std::vector<std::string>& before);
    void trimFixedWorkspaces();
    /// Whether the engine drops placement settings when @p id goes away. Those of the last workspace stay.
    [[nodiscard]] bool losesSettingsWith(WorkspaceId id) const;
    void updateWorkspaceOccupancy() noexcept;
    void notifyWorkspacesChanged();
    WorkspaceConfig m_workspaceConfig{};
    bool m_settlingWorkspaces = false;
    bool m_workspaceSettlingPaused = false;
    WorkspaceId m_activeWorkspace;
    std::uint32_t m_nextWorkspaceSerial = 1; ///< Makes the uuid of each workspace
    /// Makes the uuids of the workspaces and the stable IDs of the windows different from those of other sessions, so
    /// that nothing that was saved with an old one goes to another workspace or window.
    std::uint64_t m_sessionSeed = 0;
    [[nodiscard]] std::uint64_t sessionSeed();
    [[nodiscard]] std::string nextWorkspaceUuid();
    std::uint64_t m_nextStableViewId = 1;
    std::uint64_t m_floatingCascadeIndex = 0;
    [[nodiscard]] std::string nextStableViewId(bool isXwayland);
    std::vector<std::string> m_tagRegistry;
    std::uint64_t m_globalActiveTagMask = 0;
    std::uint64_t m_privateTagMask = 0;
    PrivacyRedactionMode m_privacyRedactionMode = PrivacyRedactionMode::Blackout;
    bool m_capturingWithoutPrivateViews = false;
    std::vector<PortalMirror> m_portalMirrors;
    std::uint64_t m_nextPortalMirrorId = 1;
    std::vector<ScratchpadEntry> m_scratchpads;
    std::string m_activeProjectName;
    std::string m_activeProjectSession;
    [[nodiscard]] ScratchpadEntry* resolveScratchpadMutable(std::string_view normalizedName) noexcept;
    [[nodiscard]] bool isScratchpadActivelyShown(ViewId viewId) const noexcept;
    [[nodiscard]] RectI computeScratchpadDropdownGeometry(const ScratchpadEntry& entry,
                                                          OutputId outputId) const noexcept;
    std::unordered_map<std::string, std::int32_t> m_overviewChipWidths;
    OverviewMeasures m_overviewMeasures;
    std::vector<OverviewStrip> m_overviewStrips;
    std::vector<OverviewZones> m_overviewZones;
    /// The workspace that each output showed when the overview opened, for Escape.
    std::vector<std::pair<OutputId, WorkspaceId>> m_overviewOriginals;
    std::vector<OverviewTab> m_overviewTabs;
    std::vector<OverviewScroll> m_overviewScrolls;
    std::uint64_t m_overviewScrollStepNs = 0;
    OverviewDragState m_overviewDrag{};
    [[nodiscard]] std::optional<std::uint8_t> findTagBit(std::string_view normalized) const noexcept;
    [[nodiscard]] std::optional<std::uint8_t> internTagBit(std::string_view normalized);
    void syncAllViewVisibilitiesAfterTagChange();
    DmabufBackendHooks m_dmabufHooks{};
    SoftwareCursorState m_cursor{};
    mutable CursorThemeCache m_cursorThemeCache;
    std::string m_appliedCursorTheme;
    std::uint32_t m_compositorCursorShape = 0;
    bool m_cursorHiddenByClient = false;
    bool m_cursorHiddenByTyping = false;
    bool m_cursorHiddenByInactivity = false;
    bool m_cursorWasVisibleBeforeAutoHide = false;
    bool m_numlockStartupApplied = false;
    bool m_inPointerFocusUpdate = false;
    std::uint64_t m_lastPointerActivityNs = 0;
    std::uint64_t m_lastUserInputNs = 0;
    ViewId m_pendingFfmView;
    bool m_pendingFfmClearFocus = false;
    std::uint64_t m_pendingFfmDeadlineNs = 0;
    bool m_pendingFfmByMotion = false; ///< See applyDeferredFocusTarget()
    ViewId m_pointerView; ///< The window below the pointer, with its frame, at the last updatePointerFocusAt()
    bool m_userActs = false; ///< See UserAct
    bool m_replacesView = false; ///< See ViewReplacement
    double m_ffmScrollAccum = 0.0;
    std::uint64_t m_lastScrollNs = 0;
    double m_scrollOriginX = 0.0;
    double m_scrollOriginY = 0.0;
    double m_shakeLastDx = 0.0;
    double m_shakeLastDy = 0.0;
    std::uint64_t m_shakeLastMotionNs = 0;
    std::uint64_t m_shakePeakNs = 0;
    std::uint32_t m_shakeReversals = 0;
    double m_shakeDistance = 0.0;
    float m_shakePeakScale = 1.0f;
    float m_cursorShakeScale = 1.0f;
    std::vector<std::uint8_t> m_hwCursorPixels;
    std::int32_t m_hwCursorWidth = 0;
    std::int32_t m_hwCursorHeight = 0;
    std::int32_t m_hwCursorStride = 0;
    SurfaceId m_hwCursorCachedSurface;
    std::uint64_t m_hwCursorCachedSurfaceSerial = 0;
    std::uint64_t m_hwCursorContentSerial = 0;
    bool m_hwCursorCachedFallback = false;
    bool m_hwCursorCachedSpriteBitmap = false;
    std::uint64_t m_hwCursorCachedSpriteSerial = 0;
    bool m_hwCursorValid = false;
    enum class HotCornerSlot : std::uint8_t {
        None = 0,
        TopLeft = 1,
        TopRight = 2,
        BottomLeft = 3,
        BottomRight = 4,
        EdgeTop = 5,
        EdgeBottom = 6,
        EdgeLeft = 7,
        EdgeRight = 8,
    };

    struct BufferedSwipeEvent
    {
        std::uint32_t timeMs = 0;
        double dx = 0.0;
        double dy = 0.0;
    };

    struct BufferedPinchEvent
    {
        std::uint32_t timeMs = 0;
        double dx = 0.0;
        double dy = 0.0;
        double scale = 1.0;
        double rotation = 0.0;
    };

    void updateHotCornersAndDndEdge(double globalX, double globalY, std::uint64_t nowNs);
    void executeHotCornerAction(HotCornerAction action);
    void clearPendingCornerAndEdgeDwell() noexcept;
    void navigateOverviewSelection(WorkspaceDirection dir);
    /// Finds what is below the window that the user drags in the overview.
    void updateOverviewDragHover();
    /// Shows the selected card of the row, from the start of the row.
    void resetOverviewCards(const OverviewSections& sections, OverviewScroll& scroll);
    void moveOverviewCards(OverviewScrollAxis& cards, std::int32_t target);
    /// True when a tab of the group of @p view wants attention.
    [[nodiscard]] bool overviewTabAsks(const ViewHot& view) const;
    /// Selects the next window in a direction. Left and right go on to the next workspace at the edge.
    void moveOverviewSelection(WorkspaceDirection dir);
    /// Moves the strip only as far as the selected window needs.
    void revealOverviewWindow(OutputId output);
    void replayBufferedSwipeToClient() noexcept;
    void replayBufferedPinchToClient() noexcept;
    void resetGestureAndEdgeState() noexcept;

    std::vector<std::string> m_screencastBlockAppIds;
    RenderCompatibilityConfig m_renderCompat{};
    WindowBehaviorConfig m_windowBehavior{};
    AppearanceConfig m_appearanceConfig{};
    std::string m_interfaceFont;
    PluginActionInvoker m_pluginActionInvoker;
    bool m_swipeGestureActive = false;
    bool m_swipeFired = false;
    bool m_swipeConsumedByPlacement = false;
    bool m_swipeOverviewInteractive = false;
    bool m_swipeOverviewStartOpen = false;
    std::uint8_t m_swipeLockedAxis = 0; // 0 = none, 1 = horizontal, 2 = vertical
    GestureDirection m_swipeDirection = GestureDirection::None;
    std::uint32_t m_swipeFingers = 0;
    std::uint32_t m_swipeBeginTimeMs = 0;
    double m_swipeAccumX = 0.0;
    double m_swipeAccumY = 0.0;
    std::vector<BufferedSwipeEvent> m_swipeBufferedUpdates;
    bool m_pinchGestureActive = false;
    bool m_pinchFired = false;
    bool m_pinchConsumedByPlacement = false;
    bool m_pinchOverviewInteractive = false;
    bool m_pinchOverviewStartOpen = false;
    std::uint32_t m_pinchFingers = 0;
    std::uint32_t m_pinchBeginTimeMs = 0;
    double m_pinchScale = 1.0;
    GestureDirection m_pinchDirection = GestureDirection::None;
    std::vector<BufferedPinchEvent> m_pinchBufferedUpdates;
    HotCornerSlot m_pendingHotCorner = HotCornerSlot::None;
    HotCornerSlot m_latchedHotCorner = HotCornerSlot::None;
    OutputId m_pendingHotCornerOutput;
    OutputId m_latchedHotCornerOutput;
    std::uint64_t m_pendingHotCornerDeadlineNs = 0;
    std::uint64_t m_lastHotCornerFireNs = 0;
    bool m_hasLastHotCornerFire = false;
    bool m_pendingDndEdgeActive = false;
    bool m_dndEdgeLatched = false;
    WorkspaceDirection m_pendingDndEdgeDir = WorkspaceDirection::Right;
    OutputId m_pendingDndEdgeOutput;
    std::uint64_t m_pendingDndEdgeDeadlineNs = 0;

    PointerObserver m_pointerObserver{};
    std::vector<OutputId> m_pointerForceSwCursorOutputs;
    std::vector<OutputId> m_pointerActiveTrailOutputs;
    bool m_pointerNeedsCursorSprite = false;
    DebugRenderMode m_debugMode = DebugRenderMode::None;
    std::array<float, 4> m_backgroundColor{0.05f, 0.06f, 0.09f, 1.0f};
    std::optional<std::uint64_t> m_clockOverrideNs;
    std::uint64_t m_usedOutputBits = 0;
    std::size_t m_lastFlattenedDrawCount = 0;
    std::uint64_t m_presentedFrameSequence = 0;
    bool m_testMode = false;
    bool m_initialized = false;
};

/// Applies several output changes as one configuration (Compositor::beginOutputChanges()).
class OutputChangeScope
{
public:
    explicit OutputChangeScope(Compositor& compositor) noexcept
        : m_compositor(compositor)
    {
        m_compositor.beginOutputChanges();
    }
    ~OutputChangeScope()
    {
        m_compositor.endOutputChanges();
    }
    OutputChangeScope(const OutputChangeScope&) = delete;
    OutputChangeScope& operator=(const OutputChangeScope&) = delete;

private:
    Compositor& m_compositor;
};

} // namespace Phosphor
