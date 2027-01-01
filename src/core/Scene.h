// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Effects.h>
#include <core/FrameArena.h>
#include <core/Handle.h>
#include <core/RectRegion.h>
#include <core/SlotMap.h>

#include <array>
#include <cstdint>
#include <memory_resource>
#include <string>

namespace Phosphor {

/// Discriminator tag for scene nodes (workspace#32 rule 3: no virtual subclasses).
enum class NodeKind : std::uint8_t {
    Root = 0,
    Output = 1,
    Layer = 2,
    WorkspaceSet = 3,
    ViewRoot = 4,
    Surface = 5,
    Rect = 6,
    Overlay = 7,
    Snapshot = 8,
    Blur = 9,
};

enum class NodeFlags : std::uint16_t {
    None = 0,
    Enabled = 1u << 0,
    Opaque = 1u << 1,
    /// Clips descendant nodes to this node's global bounds during flatten.
    ClipChildren = 1u << 2,
    /// flatten() gives the node and its descendants after all others of the child of the root that they are in. Such a
    /// node inside another one stays in it.
    InFrontOfLayer = 1u << 3,
    /// For a child of the root: its nodes with InFrontOfLayer come after the next layer too. A flatten() of this layer
    /// alone leaves them out.
    FrontAboveNextLayer = 1u << 4,
    /// An animation shows the node and its descendants at another place than their geometry. See
    /// FlattenCull::KeepDrawnElsewhere.
    DrawnElsewhere = 1u << 5,
    /// The node and its descendants move with a window that an animation stretches, and keep their own size: a button
    /// of the title bar, a popup.
    KeepsSize = 1u << 6,
};

/// What flatten() does with a node with NodeFlags::DrawnElsewhere that is outside the clip bounds.
enum class FlattenCull : std::uint8_t {
    ByGeometry,
    /// The caller knows where the node is shown, and leaves it out itself.
    KeepDrawnElsewhere,
};

/// What flatten() does with a subtree root that is not enabled, such as a window of another workspace.
enum class FlattenRoot : std::uint8_t {
    IfEnabled,
    Always,
};

[[nodiscard]] constexpr NodeFlags operator|(NodeFlags a, NodeFlags b) noexcept
{
    return static_cast<NodeFlags>(static_cast<std::uint16_t>(a) | static_cast<std::uint16_t>(b));
}

[[nodiscard]] constexpr NodeFlags operator&(NodeFlags a, NodeFlags b) noexcept
{
    return static_cast<NodeFlags>(static_cast<std::uint16_t>(a) & static_cast<std::uint16_t>(b));
}

[[nodiscard]] constexpr bool hasNodeFlag(NodeFlags flags, NodeFlags bit) noexcept
{
    return bit != NodeFlags::None && (flags & bit) == bit;
}

/// Hot per-node layout, tree links, and entity references read during flatten and hit tests.
struct NodeHot
{
    NodeId parent;
    NodeId firstChild;
    NodeId lastChild;
    NodeId prevSibling;
    NodeId nextSibling;

    SurfaceId surface;
    ViewId view;
    GhostId ghost;
    OutputId output;
    std::uint64_t externalTextureId = 0;

    RectI localGeometry;
    RectI cutoutLocalGeometry;
    /// The rect that ClipChildren clips the children to, in the coordinates of this node. Empty means the bounds
    /// of the node.
    RectI childClipLocalGeometry;
    RectI shownClipLocalGeometry; ///< See Scene::setShownClip()
    RectI crop; ///< See Scene::setCrop()
    std::array<float, 4> colorRgba{1.0f, 1.0f, 1.0f, 1.0f};
    float opacity = 1.0f;
    float shadowSoftness = 0.0f;
    std::array<float, 2> shadowOffset{0.0f, 0.0f};
    BlurParams blur{};
    std::int32_t zOrder = 0;
    std::array<std::uint16_t, 4> cornerRadii{0, 0, 0, 0};
    std::int32_t cornerReach = 0; ///< See Scene::setCornerRadii()
    std::array<std::uint16_t, 4> cutoutCornerRadii{0, 0, 0, 0};
    NodeFlags flags = NodeFlags::Enabled;
    NodeKind kind = NodeKind::Surface;
};

/// Cold per-node metadata kept separate from hot traversal arrays.
struct NodeCold
{
    std::string debugName;
};

/// Flattened draw-list record emitted into the per-frame FrameArena.
struct DrawListEntry
{
    NodeId node;
    SurfaceId surface;
    ViewId view;
    /// The view that the node is a part of. The subsurfaces and the popups of a window have no view of their own.
    ViewId owner;
    GhostId ghost;
    std::uint64_t externalTextureId = 0;
    RectI globalGeometry;
    /// The global geometry of the outermost node with NodeFlags::KeepsSize around this one, or of this one.
    RectI keepsSizeGeometry;
    bool keepsSize = false; ///< True if keepsSizeGeometry has a value. A container can have no size.
    RectI cutoutGlobalGeometry;
    RectI crop; ///< See Scene::setCrop(). Empty when the crop cuts nothing from the bounds that flatten() got.
    std::array<float, 4> srcUv{0.0f, 0.0f, 1.0f, 1.0f};
    std::array<float, 4> colorRgba{1.0f, 1.0f, 1.0f, 1.0f};
    float opacity = 1.0f;
    float shadowSoftness = 0.0f;
    std::array<float, 2> shadowOffset{0.0f, 0.0f};
    BlurParams blur{};
    std::array<std::uint16_t, 4> cornerRadii{0, 0, 0, 0};
    std::int32_t cornerReach = 0; ///< See Scene::setCornerRadii()
    std::array<std::uint16_t, 4> cutoutCornerRadii{0, 0, 0, 0};
    NodeFlags flags = NodeFlags::None;
    NodeKind kind = NodeKind::Surface;
};

/**
 * @brief Data-oriented scene tree stored as generational handle links in a SlotMap.
 *
 * Mutations set a dirty flag. Before each frame, flatten() walks the tree in
 * stacking order (bottom to top) and writes a contiguous DrawListEntry array
 * into the caller's FrameArena so visibility, damage, scanout, and input hit
 * tests scan flat memory rather than chasing tree pointers.
 */
class Scene
{
public:
    Scene();

    [[nodiscard]] NodeId root() const noexcept
    {
        return m_root;
    }

    [[nodiscard]] NodeId createNode(NodeKind kind, NodeId parent = {}, std::string debugName = {});
    bool destroyNode(NodeId id);

    bool reparent(NodeId child, NodeId newParent);
    bool placeBefore(NodeId node, NodeId sibling);
    bool placeAfter(NodeId node, NodeId sibling);
    bool raiseToTop(NodeId node);
    bool lowerToBottom(NodeId node);

    bool setGeometry(NodeId id, const RectI& localGeometry);
    bool setPosition(NodeId id, std::int32_t x, std::int32_t y);
    bool setSize(NodeId id, std::int32_t width, std::int32_t height);
    bool setEnabled(NodeId id, bool enabled);
    /// See NodeFlags::InFrontOfLayer.
    bool setInFrontOfLayer(NodeId id, bool inFront);
    /// True if @p id or a node around it has NodeFlags::InFrontOfLayer.
    [[nodiscard]] bool isInFrontOfLayer(NodeId id) const noexcept;
    /// See NodeFlags::FrontAboveNextLayer.
    bool setFrontAboveNextLayer(NodeId id);
    bool setSurface(NodeId id, SurfaceId surface);
    bool setView(NodeId id, ViewId view);
    bool setGhost(NodeId id, GhostId ghost);
    bool setOutput(NodeId id, OutputId output);
    bool setExternalTextureId(NodeId id, std::uint64_t textureId);
    bool setOpacity(NodeId id, float opacity);
    bool setColor(NodeId id, const std::array<float, 4>& colorRgba);
    bool setOpaque(NodeId id, bool opaque);
    /// See NodeFlags::DrawnElsewhere.
    bool setDrawnElsewhere(NodeId id, bool elsewhere);
    /// See NodeFlags::KeepsSize.
    bool setKeepsSize(NodeId id, bool keepsSize);
    /// Turns the clip of the children on or off. The clip is the bounds of the node.
    bool setClipChildren(NodeId id, bool clip);
    /// Clips the children to @p localClip, in the coordinates of the node.
    bool setClipChildrenRect(NodeId id, const RectI& localClip);
    /// The clip of the children while they are drawn elsewhere (NodeFlags::DrawnElsewhere):
    /// FlattenCull::KeepDrawnElsewhere uses it in place of the clip of setClipChildrenRect(). An empty one is none. The
    /// input and the outputs of a window always follow the clip at rest.
    bool setShownClip(NodeId id, const RectI& localClip);
    /// Shows the node and its descendants only inside @p crop, in the coordinates of the root. The crop does not move
    /// with the node, and an empty one is none. Unlike ClipChildren it comes after the transforms and it changes no
    /// size, so it cuts no corner or shadow into a new shape. It does not count for a descendant with InFrontOfLayer.
    bool setCrop(NodeId id, const RectI& crop);
    /// The crop that counts for @p node, from the node itself or one around it.
    [[nodiscard]] RectI cropOf(NodeId node) const noexcept;
    /// The global rect that a node with ClipChildren clips its children to, for the node at (@p gx, @p gy).
    [[nodiscard]] static RectI childClipRect(const NodeHot& h, std::int32_t gx, std::int32_t gy) noexcept
    {
        return h.childClipLocalGeometry.isEmpty() ? RectI{gx, gy, h.localGeometry.width, h.localGeometry.height}
                                                  : h.childClipLocalGeometry.translated(gx, gy);
    }
    /// Round the corners of the node. Nodes that are parts of one box, one above the other, take the corners of the
    /// whole box: @p reach is how far the box goes on below the node, or above it for a negative value.
    bool setCornerRadii(NodeId id, const std::array<std::uint16_t, 4>& radii, std::int32_t reach = 0);
    /// Take a round box out of the node. The blur of a blur node does the opposite: it stays inside the box.
    bool setCutout(NodeId id, const RectI& localCutout, const std::array<std::uint16_t, 4>& cutoutRadii);
    bool setShadowSoftness(NodeId id, float softnessPx);
    bool setShadowParams(NodeId id, float softnessPx, float offsetX, float offsetY);
    bool setBlurParams(NodeId id, const BlurParams& params);

    [[nodiscard]] bool isAlive(NodeId id) const noexcept
    {
        return m_nodes.alive(id);
    }

    [[nodiscard]] const NodeHot* hot(NodeId id) const noexcept
    {
        return m_nodes.hot(id);
    }

    [[nodiscard]] const NodeCold* cold(NodeId id) const noexcept
    {
        return m_nodes.cold(id);
    }

    [[nodiscard]] std::size_t nodeCount() const noexcept
    {
        return m_nodes.size();
    }

    [[nodiscard]] bool isDirty() const noexcept
    {
        return m_dirty;
    }

    void clearDirty() noexcept
    {
        m_dirty = false;
    }

    /// Reset the scene to a fresh empty root node.
    void clear();

    /// Compute the global (root-relative) geometry of @p id by accumulating ancestor offsets.
    [[nodiscard]] RectI globalGeometry(NodeId id) const noexcept;

    /// True if @p candidateAncestor is @p node or an ancestor of @p node in the scene tree.
    [[nodiscard]] bool isAncestor(NodeId candidateAncestor, NodeId node) const noexcept;

    /**
     * @brief Flatten all enabled descendants of @p subtreeRoot into @p out in
     *        stacking order (bottom to top) with accumulated global coordinates.
     *
     * If @p clipBounds is non-empty, only leaf renderable entries whose global
     * geometry intersects @p clipBounds are emitted.
     *
     * A crop of @p subtreeRoot or of a node around it does not count, so the
     * picture of one window has all of it. @p crop takes the place of such a crop,
     * in the coordinates of @p clipBounds.
     */
    void flatten(NodeId subtreeRoot, const RectI& clipBounds, std::pmr::vector<DrawListEntry>& out,
                 const RectI& crop = {}, FlattenCull cull = FlattenCull::ByGeometry,
                 FlattenRoot root = FlattenRoot::IfEnabled) const;

    /// Convenience helper flattening from the scene root.
    void flattenAll(std::pmr::vector<DrawListEntry>& out) const
    {
        flatten(m_root, {}, out);
    }

    /// Count enabled renderable entries from the scene root without allocating DrawListEntry items.
    [[nodiscard]] std::size_t countRenderableDraws(std::pmr::memory_resource* scratchResource) const;

private:
    void unlink(NodeId id);
    void linkAsLastChild(NodeId id, NodeId parentId);
    void destroySubtree(NodeId id);

    SlotMap<NodeId, NodeHot, NodeCold> m_nodes;
    NodeId m_root;
    bool m_dirty = true;
};

} // namespace Phosphor
