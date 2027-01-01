// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <core/Scene.h>
#include <core/Trace.h>

#include <algorithm>
#include <utility>

namespace Phosphor {

namespace {

struct FlattenFrame
{
    NodeId node;
    std::int32_t offsetX = 0;
    std::int32_t offsetY = 0;
    float opacity = 1.0f;
    bool hasClip = false;
    RectI clipRect;
    bool frontDone = false; ///< The node, or one around it, has had its turn for NodeFlags::InFrontOfLayer.
    bool isEndOfLayer = false; ///< No node: all others of the layer are done.
    RectI crop = {};
    bool drawnElsewhere = false; ///< The node, or one around it, has NodeFlags::DrawnElsewhere.
    ViewId owner = {}; ///< See DrawListEntry::owner
    bool keepsSize = false;
    RectI keepsSizeGeometry = {}; ///< See DrawListEntry::keepsSizeGeometry
};

[[nodiscard]] bool isRenderableKind(NodeKind kind) noexcept
{
    switch (kind) {
    case NodeKind::Surface:
    case NodeKind::Rect:
    case NodeKind::Overlay:
    case NodeKind::Snapshot:
    case NodeKind::Blur:
        return true;
    case NodeKind::Root:
    case NodeKind::Output:
    case NodeKind::Layer:
    case NodeKind::WorkspaceSet:
    case NodeKind::ViewRoot:
        return false;
    }
    return false;
}

} // namespace

Scene::Scene()
{
    m_nodes.reserve(256);
    clear();
}

void Scene::clear()
{
    m_nodes.clear();
    NodeHot rootHot;
    rootHot.kind = NodeKind::Root;
    rootHot.flags = NodeFlags::Enabled;
    NodeCold rootCold;
    rootCold.debugName = "root";
    m_root = m_nodes.emplace(std::move(rootHot), std::move(rootCold));
    m_dirty = true;
}

RectI Scene::globalGeometry(NodeId id) const noexcept
{
    const NodeHot* const leaf = m_nodes.hot(id);
    if (!leaf) {
        return {};
    }
    std::int64_t gx = leaf->localGeometry.x;
    std::int64_t gy = leaf->localGeometry.y;
    NodeId cur = leaf->parent;
    std::uint32_t depth = 0;
    while (cur.isValid() && depth < 128) {
        const NodeHot* const p = m_nodes.hot(cur);
        if (!p) {
            break;
        }
        gx += p->localGeometry.x;
        gy += p->localGeometry.y;
        cur = p->parent;
        ++depth;
    }
    return RectI{RectI::clampInt32(gx), RectI::clampInt32(gy), leaf->localGeometry.width, leaf->localGeometry.height};
}

NodeId Scene::createNode(NodeKind kind, NodeId parent, std::string debugName)
{
    const NodeId targetParent = parent.isValid() && m_nodes.alive(parent) ? parent : m_root;
    NodeHot hot;
    hot.kind = kind;
    hot.flags = NodeFlags::Enabled;
    NodeCold cold;
    cold.debugName = std::move(debugName);
    const NodeId id = m_nodes.emplace(std::move(hot), std::move(cold));
    linkAsLastChild(id, targetParent);
    m_dirty = true;
    return id;
}

bool Scene::destroyNode(NodeId id)
{
    if (!id.isValid() || id == m_root || !m_nodes.alive(id)) {
        return false;
    }
    unlink(id);
    destroySubtree(id);
    m_dirty = true;
    return true;
}

void Scene::destroySubtree(NodeId id)
{
    std::vector<NodeId> stack;
    stack.push_back(id);
    while (!stack.empty()) {
        const NodeId current = stack.back();
        stack.pop_back();
        const NodeHot* const h = m_nodes.hot(current);
        if (!h) {
            continue;
        }
        NodeId child = h->firstChild;
        while (child.isValid()) {
            const NodeHot* const ch = m_nodes.hot(child);
            const NodeId next = ch ? ch->nextSibling : NodeId{};
            stack.push_back(child);
            child = next;
        }
        m_nodes.erase(current);
    }
}

bool Scene::isAncestor(NodeId candidateAncestor, NodeId node) const noexcept
{
    NodeId cur = node;
    while (cur.isValid()) {
        if (cur == candidateAncestor) {
            return true;
        }
        const NodeHot* const h = m_nodes.hot(cur);
        cur = h ? h->parent : NodeId{};
    }
    return false;
}

void Scene::unlink(NodeId id)
{
    NodeHot* const node = m_nodes.hot(id);
    if (!node || !node->parent.isValid()) {
        return;
    }
    NodeHot* const parent = m_nodes.hot(node->parent);
    if (parent) {
        if (parent->firstChild == id) {
            parent->firstChild = node->nextSibling;
        }
        if (parent->lastChild == id) {
            parent->lastChild = node->prevSibling;
        }
    }
    if (node->prevSibling.isValid()) {
        if (NodeHot* const prev = m_nodes.hot(node->prevSibling)) {
            prev->nextSibling = node->nextSibling;
        }
    }
    if (node->nextSibling.isValid()) {
        if (NodeHot* const next = m_nodes.hot(node->nextSibling)) {
            next->prevSibling = node->prevSibling;
        }
    }
    node->parent = {};
    node->prevSibling = {};
    node->nextSibling = {};
}

void Scene::linkAsLastChild(NodeId id, NodeId parentId)
{
    NodeHot* const node = m_nodes.hot(id);
    NodeHot* const parent = m_nodes.hot(parentId);
    if (!node || !parent) {
        return;
    }
    node->parent = parentId;
    node->prevSibling = parent->lastChild;
    node->nextSibling = {};
    if (parent->lastChild.isValid()) {
        if (NodeHot* const oldLast = m_nodes.hot(parent->lastChild)) {
            oldLast->nextSibling = id;
        }
    } else {
        parent->firstChild = id;
    }
    parent->lastChild = id;
}

bool Scene::reparent(NodeId child, NodeId newParent)
{
    if (!child.isValid() || child == m_root || !m_nodes.alive(child) || !m_nodes.alive(newParent)) {
        return false;
    }
    if (child == newParent || isAncestor(child, newParent)) {
        return false;
    }
    unlink(child);
    linkAsLastChild(child, newParent);
    m_dirty = true;
    return true;
}

bool Scene::placeBefore(NodeId node, NodeId sibling)
{
    if (!node.isValid() || !sibling.isValid() || node == sibling) {
        return false;
    }
    const NodeHot* const nh = m_nodes.hot(node);
    const NodeHot* const sh = m_nodes.hot(sibling);
    if (!nh || !sh || !sh->parent.isValid() || isAncestor(node, sh->parent)) {
        return false;
    }
    const NodeId parentId = sh->parent;
    unlink(node);

    NodeHot* const n = m_nodes.hot(node);
    NodeHot* const s = m_nodes.hot(sibling);
    NodeHot* const p = m_nodes.hot(parentId);
    n->parent = parentId;
    n->nextSibling = sibling;
    n->prevSibling = s->prevSibling;
    if (s->prevSibling.isValid()) {
        if (NodeHot* const prev = m_nodes.hot(s->prevSibling)) {
            prev->nextSibling = node;
        }
    } else if (p) {
        p->firstChild = node;
    }
    s->prevSibling = node;
    m_dirty = true;
    return true;
}

bool Scene::placeAfter(NodeId node, NodeId sibling)
{
    if (!node.isValid() || !sibling.isValid() || node == sibling) {
        return false;
    }
    const NodeHot* const nh = m_nodes.hot(node);
    const NodeHot* const sh = m_nodes.hot(sibling);
    if (!nh || !sh || !sh->parent.isValid() || isAncestor(node, sh->parent)) {
        return false;
    }
    const NodeId parentId = sh->parent;
    unlink(node);

    NodeHot* const n = m_nodes.hot(node);
    NodeHot* const s = m_nodes.hot(sibling);
    NodeHot* const p = m_nodes.hot(parentId);
    n->parent = parentId;
    n->prevSibling = sibling;
    n->nextSibling = s->nextSibling;
    if (s->nextSibling.isValid()) {
        if (NodeHot* const next = m_nodes.hot(s->nextSibling)) {
            next->prevSibling = node;
        }
    } else if (p) {
        p->lastChild = node;
    }
    s->nextSibling = node;
    m_dirty = true;
    return true;
}

bool Scene::raiseToTop(NodeId node)
{
    const NodeHot* const nh = m_nodes.hot(node);
    if (!nh || !nh->parent.isValid()) {
        return false;
    }
    const NodeId parentId = nh->parent;
    const NodeHot* const ph = m_nodes.hot(parentId);
    if (!ph || ph->lastChild == node) {
        return true;
    }
    unlink(node);
    linkAsLastChild(node, parentId);
    m_dirty = true;
    return true;
}

bool Scene::lowerToBottom(NodeId node)
{
    const NodeHot* const nh = m_nodes.hot(node);
    if (!nh || !nh->parent.isValid()) {
        return false;
    }
    const NodeHot* const ph = m_nodes.hot(nh->parent);
    if (!ph || ph->firstChild == node) {
        return true;
    }
    return placeBefore(node, ph->firstChild);
}

bool Scene::setGeometry(NodeId id, const RectI& localGeometry)
{
    NodeHot* const h = m_nodes.hot(id);
    if (!h) {
        return false;
    }
    if (h->localGeometry != localGeometry) {
        h->localGeometry = localGeometry;
        m_dirty = true;
    }
    return true;
}

bool Scene::setPosition(NodeId id, std::int32_t x, std::int32_t y)
{
    NodeHot* const h = m_nodes.hot(id);
    if (!h) {
        return false;
    }
    if (h->localGeometry.x != x || h->localGeometry.y != y) {
        h->localGeometry.x = x;
        h->localGeometry.y = y;
        m_dirty = true;
    }
    return true;
}

bool Scene::setSize(NodeId id, std::int32_t width, std::int32_t height)
{
    NodeHot* const h = m_nodes.hot(id);
    if (!h) {
        return false;
    }
    if (h->localGeometry.width != width || h->localGeometry.height != height) {
        h->localGeometry.width = width;
        h->localGeometry.height = height;
        m_dirty = true;
    }
    return true;
}

bool Scene::setInFrontOfLayer(NodeId id, bool inFront)
{
    NodeHot* const h = m_nodes.hot(id);
    if (!h) {
        return false;
    }
    if (hasNodeFlag(h->flags, NodeFlags::InFrontOfLayer) != inFront) {
        h->flags = static_cast<NodeFlags>(static_cast<std::uint16_t>(h->flags)
                                          ^ static_cast<std::uint16_t>(NodeFlags::InFrontOfLayer));
        m_dirty = true;
    }
    return true;
}

bool Scene::isInFrontOfLayer(NodeId id) const noexcept
{
    const NodeHot* h = m_nodes.hot(id);
    while (h && !hasNodeFlag(h->flags, NodeFlags::InFrontOfLayer)) {
        h = m_nodes.hot(h->parent);
    }
    return h != nullptr;
}

bool Scene::setFrontAboveNextLayer(NodeId id)
{
    NodeHot* const h = m_nodes.hot(id);
    if (!h) {
        return false;
    }
    h->flags = h->flags | NodeFlags::FrontAboveNextLayer;
    m_dirty = true;
    return true;
}

bool Scene::setCrop(NodeId id, const RectI& crop)
{
    NodeHot* const h = m_nodes.hot(id);
    if (!h) {
        return false;
    }
    if (h->crop != crop) {
        h->crop = crop;
        m_dirty = true;
    }
    return true;
}

RectI Scene::cropOf(NodeId node) const noexcept
{
    for (const NodeHot* h = m_nodes.hot(node); h; h = m_nodes.hot(h->parent)) {
        if (!h->crop.isEmpty() || hasNodeFlag(h->flags, NodeFlags::InFrontOfLayer)) {
            return h->crop;
        }
    }
    return {};
}

bool Scene::setEnabled(NodeId id, bool enabled)
{
    NodeHot* const h = m_nodes.hot(id);
    if (!h) {
        return false;
    }
    const bool wasEnabled = hasNodeFlag(h->flags, NodeFlags::Enabled);
    if (wasEnabled != enabled) {
        if (enabled) {
            h->flags = h->flags | NodeFlags::Enabled;
        } else {
            h->flags =
                static_cast<NodeFlags>(static_cast<std::uint16_t>(h->flags)
                                       & static_cast<std::uint16_t>(~static_cast<std::uint16_t>(NodeFlags::Enabled)));
        }
        m_dirty = true;
    }
    return true;
}

bool Scene::setSurface(NodeId id, SurfaceId surface)
{
    NodeHot* const h = m_nodes.hot(id);
    if (!h) {
        return false;
    }
    if (h->surface != surface) {
        h->surface = surface;
        m_dirty = true;
    }
    return true;
}

bool Scene::setView(NodeId id, ViewId view)
{
    NodeHot* const h = m_nodes.hot(id);
    if (!h) {
        return false;
    }
    if (h->view != view) {
        h->view = view;
        m_dirty = true;
    }
    return true;
}

bool Scene::setGhost(NodeId id, GhostId ghost)
{
    NodeHot* const h = m_nodes.hot(id);
    if (!h) {
        return false;
    }
    if (h->ghost != ghost) {
        h->ghost = ghost;
        m_dirty = true;
    }
    return true;
}

bool Scene::setOutput(NodeId id, OutputId output)
{
    NodeHot* const h = m_nodes.hot(id);
    if (!h) {
        return false;
    }
    if (h->output != output) {
        h->output = output;
        m_dirty = true;
    }
    return true;
}

bool Scene::setExternalTextureId(NodeId id, std::uint64_t textureId)
{
    NodeHot* const h = m_nodes.hot(id);
    if (!h) {
        return false;
    }
    if (h->externalTextureId != textureId) {
        h->externalTextureId = textureId;
        m_dirty = true;
    }
    return true;
}

bool Scene::setOpacity(NodeId id, float opacity)
{
    NodeHot* const h = m_nodes.hot(id);
    if (!h) {
        return false;
    }
    const float clamped = std::clamp(opacity, 0.0f, 1.0f);
    if (h->opacity != clamped) {
        h->opacity = clamped;
        m_dirty = true;
    }
    return true;
}

bool Scene::setColor(NodeId id, const std::array<float, 4>& colorRgba)
{
    NodeHot* const h = m_nodes.hot(id);
    if (!h) {
        return false;
    }
    if (h->colorRgba != colorRgba) {
        h->colorRgba = colorRgba;
        m_dirty = true;
    }
    return true;
}

bool Scene::setOpaque(NodeId id, bool opaque)
{
    NodeHot* const h = m_nodes.hot(id);
    if (!h) {
        return false;
    }
    const bool wasOpaque = hasNodeFlag(h->flags, NodeFlags::Opaque);
    if (wasOpaque != opaque) {
        if (opaque) {
            h->flags = h->flags | NodeFlags::Opaque;
        } else {
            h->flags =
                static_cast<NodeFlags>(static_cast<std::uint16_t>(h->flags)
                                       & static_cast<std::uint16_t>(~static_cast<std::uint16_t>(NodeFlags::Opaque)));
        }
        m_dirty = true;
    }
    return true;
}

bool Scene::setDrawnElsewhere(NodeId id, bool elsewhere)
{
    NodeHot* const h = m_nodes.hot(id);
    if (!h) {
        return false;
    }
    // This changes no pixels alone, and the owner of the animation damages where the window is shown.
    if (hasNodeFlag(h->flags, NodeFlags::DrawnElsewhere) != elsewhere) {
        h->flags = static_cast<NodeFlags>(static_cast<std::uint16_t>(h->flags)
                                          ^ static_cast<std::uint16_t>(NodeFlags::DrawnElsewhere));
    }
    return true;
}

bool Scene::setKeepsSize(NodeId id, bool keepsSize)
{
    NodeHot* const h = m_nodes.hot(id);
    if (!h) {
        return false;
    }
    if (hasNodeFlag(h->flags, NodeFlags::KeepsSize) != keepsSize) {
        h->flags = static_cast<NodeFlags>(static_cast<std::uint16_t>(h->flags)
                                          ^ static_cast<std::uint16_t>(NodeFlags::KeepsSize));
        m_dirty = true;
    }
    return true;
}

bool Scene::setClipChildren(NodeId id, bool clip)
{
    NodeHot* const h = m_nodes.hot(id);
    if (!h) {
        return false;
    }
    const bool wasClip = hasNodeFlag(h->flags, NodeFlags::ClipChildren);
    if (wasClip != clip) {
        if (clip) {
            h->flags = h->flags | NodeFlags::ClipChildren;
        } else {
            h->flags = static_cast<NodeFlags>(
                static_cast<std::uint16_t>(h->flags)
                & static_cast<std::uint16_t>(~static_cast<std::uint16_t>(NodeFlags::ClipChildren)));
        }
        m_dirty = true;
    }
    if (!h->childClipLocalGeometry.isEmpty()) {
        h->childClipLocalGeometry = {};
        m_dirty = true;
    }
    return true;
}

bool Scene::setClipChildrenRect(NodeId id, const RectI& localClip)
{
    NodeHot* const h = m_nodes.hot(id);
    if (!h) {
        return false;
    }
    if (!hasNodeFlag(h->flags, NodeFlags::ClipChildren) || h->childClipLocalGeometry != localClip) {
        h->flags = h->flags | NodeFlags::ClipChildren;
        h->childClipLocalGeometry = localClip;
        m_dirty = true;
    }
    return true;
}

bool Scene::setShownClip(NodeId id, const RectI& localClip)
{
    NodeHot* const h = m_nodes.hot(id);
    if (!h) {
        return false;
    }
    if (h->shownClipLocalGeometry != localClip) {
        h->shownClipLocalGeometry = localClip;
        m_dirty = true;
    }
    return true;
}

bool Scene::setCornerRadii(NodeId id, const std::array<std::uint16_t, 4>& radii, std::int32_t reach)
{
    NodeHot* const h = m_nodes.hot(id);
    if (!h) {
        return false;
    }
    if (h->cornerRadii != radii || h->cornerReach != reach) {
        h->cornerRadii = radii;
        h->cornerReach = reach;
        m_dirty = true;
    }
    return true;
}

bool Scene::setCutout(NodeId id, const RectI& localCutout, const std::array<std::uint16_t, 4>& cutoutRadii)
{
    NodeHot* const h = m_nodes.hot(id);
    if (!h) {
        return false;
    }
    if (h->cutoutLocalGeometry != localCutout || h->cutoutCornerRadii != cutoutRadii) {
        h->cutoutLocalGeometry = localCutout;
        h->cutoutCornerRadii = cutoutRadii;
        m_dirty = true;
    }
    return true;
}

bool Scene::setShadowSoftness(NodeId id, float softnessPx)
{
    return setShadowParams(id, softnessPx, 0.0f, 0.0f);
}

bool Scene::setShadowParams(NodeId id, float softnessPx, float offsetX, float offsetY)
{
    NodeHot* const h = m_nodes.hot(id);
    if (!h) {
        return false;
    }
    const float clamped = std::max(0.0f, softnessPx);
    const std::array<float, 2> off{offsetX, offsetY};
    if (h->shadowSoftness != clamped || h->shadowOffset != off) {
        h->shadowSoftness = clamped;
        h->shadowOffset = off;
        m_dirty = true;
    }
    return true;
}

bool Scene::setBlurParams(NodeId id, const BlurParams& params)
{
    NodeHot* const h = m_nodes.hot(id);
    if (!h) {
        return false;
    }
    BlurParams clamped = params;
    clamped.strength = std::clamp(clamped.strength, 0.0f, 1.0f);
    clamped.radiusPx = std::clamp<std::uint16_t>(clamped.radiusPx, 0, 64);
    clamped.noise = std::clamp(clamped.noise, 0.0f, 0.25f);
    clamped.brightness = std::clamp(clamped.brightness, 0.2f, 2.0f);
    clamped.contrast = std::clamp(clamped.contrast, 0.2f, 2.0f);
    clamped.saturation = std::clamp(clamped.saturation, 0.0f, 2.0f);
    clamped.ignoreAlphaThreshold = std::clamp(clamped.ignoreAlphaThreshold, 0.0f, 1.0f);
    if (h->blur != clamped) {
        h->blur = clamped;
        m_dirty = true;
    }
    return true;
}

void Scene::flatten(NodeId subtreeRoot, const RectI& clipBounds, std::pmr::vector<DrawListEntry>& out,
                    const RectI& crop, FlattenCull cull, FlattenRoot root) const
{
    PHOSPHOR_ZONE_SCOPED_N("Scene::flatten");
    out.clear();
    if (!m_nodes.alive(subtreeRoot)) {
        return;
    }

    // Use the caller's pmr memory resource so steady-state flatten performs zero heap allocations.
    // Pre-size up to node count (capped at 2048) to avoid monotonic arena growth waste on wide layers.
    std::pmr::vector<FlattenFrame> stack(out.get_allocator().resource());
    stack.reserve(std::clamp<std::size_t>(m_nodes.size(), 64, 2048));
    stack.push_back(FlattenFrame{subtreeRoot, 0, 0, 1.0f, false, RectI{}});
    stack.back().crop = crop;
    // The nodes with InFrontOfLayer that wait for the end of their layer, or of the subtree.
    std::pmr::vector<FlattenFrame> front(out.get_allocator().resource());
    const auto takeFront = [&stack, &front] {
        for (; !front.empty(); front.pop_back()) {
            stack.push_back(front.back());
            stack.back().frontDone = true;
            stack.back().crop = RectI{};
        }
    };

    while (!stack.empty() || !front.empty()) {
        if (stack.empty()) {
            if (hasNodeFlag(m_nodes.hot(subtreeRoot)->flags, NodeFlags::FrontAboveNextLayer)) {
                break;
            }
            takeFront();
        }
        const FlattenFrame frame = stack.back();
        stack.pop_back();
        if (frame.isEndOfLayer) {
            takeFront();
            continue;
        }

        const NodeHot* const h = m_nodes.hot(frame.node);
        const bool isShownRoot = root == FlattenRoot::Always && frame.node == subtreeRoot;
        if (!h || !(isShownRoot || hasNodeFlag(h->flags, NodeFlags::Enabled))) {
            continue;
        }
        if (hasNodeFlag(h->flags, NodeFlags::InFrontOfLayer) && !frame.frontDone && frame.node != subtreeRoot) {
            front.push_back(frame);
            continue;
        }
        // A container of a surface is a Layer node too, but only the children of the root are layers of the screen.
        if (h->kind == NodeKind::Layer && h->parent == m_root
            && !hasNodeFlag(h->flags, NodeFlags::FrontAboveNextLayer)) {
            FlattenFrame end;
            end.isEndOfLayer = true;
            stack.push_back(end);
        }

        const std::int32_t gx = frame.offsetX + h->localGeometry.x;
        const std::int32_t gy = frame.offsetY + h->localGeometry.y;
        const RectI globalGeom{gx, gy, h->localGeometry.width, h->localGeometry.height};
        const float combinedOpacity = frame.opacity * h->opacity;
        const bool drawnElsewhere = frame.drawnElsewhere || hasNodeFlag(h->flags, NodeFlags::DrawnElsewhere);
        const ViewId owner = h->view.isValid() ? h->view : frame.owner;
        const bool keepsSize = frame.keepsSize || hasNodeFlag(h->flags, NodeFlags::KeepsSize);
        const RectI keepsSizeGeometry = keepsSize && !frame.keepsSize ? globalGeom : frame.keepsSizeGeometry;
        const RectI shownIn = h->crop.isEmpty() || frame.node == subtreeRoot ? frame.crop : h->crop;
        const bool keep = drawnElsewhere && cull == FlattenCull::KeepDrawnElsewhere;
        const bool isCroppedAway =
            !keep && !shownIn.isEmpty() && !clipBounds.isEmpty() && !shownIn.intersects(clipBounds);

        if (isRenderableKind(h->kind) && !isCroppedAway) {
            RectI clippedGeom = globalGeom;
            std::array<float, 4> srcUv{0.0f, 0.0f, 1.0f, 1.0f};
            if (frame.hasClip) {
                clippedGeom = globalGeom.intersected(frame.clipRect);
                if (!clippedGeom.isEmpty() && globalGeom.width > 0 && globalGeom.height > 0
                    && clippedGeom != globalGeom) {
                    const float invW = 1.0f / static_cast<float>(globalGeom.width);
                    const float invH = 1.0f / static_cast<float>(globalGeom.height);
                    srcUv[0] = static_cast<float>(clippedGeom.x - globalGeom.x) * invW;
                    srcUv[1] = static_cast<float>(clippedGeom.y - globalGeom.y) * invH;
                    srcUv[2] = static_cast<float>(clippedGeom.right64() - globalGeom.x) * invW;
                    srcUv[3] = static_cast<float>(clippedGeom.bottom64() - globalGeom.y) * invH;
                }
            }
            if (!clippedGeom.isEmpty() && (clipBounds.isEmpty() || keep || clippedGeom.intersects(clipBounds))) {
                DrawListEntry entry;
                entry.node = frame.node;
                entry.surface = h->surface;
                entry.view = h->view;
                entry.owner = owner;
                entry.keepsSize = keepsSize;
                entry.keepsSizeGeometry = keepsSizeGeometry;
                entry.ghost = h->ghost;
                entry.externalTextureId = h->externalTextureId;
                entry.globalGeometry = clippedGeom;
                if (clipBounds.isEmpty() || shownIn.intersected(clipBounds) != clipBounds) {
                    entry.crop = shownIn;
                }
                if (!h->cutoutLocalGeometry.isEmpty()) {
                    entry.cutoutGlobalGeometry = h->cutoutLocalGeometry.translated(gx, gy);
                    entry.cutoutCornerRadii = h->cutoutCornerRadii;
                }
                entry.srcUv = srcUv;
                entry.colorRgba = h->colorRgba;
                entry.opacity = combinedOpacity;
                entry.shadowSoftness = h->shadowSoftness;
                entry.shadowOffset = h->shadowOffset;
                entry.blur = h->blur;
                entry.cornerRadii = h->cornerRadii;
                entry.cornerReach = h->cornerReach;
                entry.flags = h->flags;
                entry.kind = h->kind;
                out.push_back(entry);
            }
        }

        bool childHasClip = frame.hasClip;
        RectI childClip = frame.clipRect;
        if (hasNodeFlag(h->flags, NodeFlags::ClipChildren)) {
            const RectI ownClip = keep && !h->shownClipLocalGeometry.isEmpty()
                ? h->shownClipLocalGeometry.translated(gx, gy)
                : childClipRect(*h, gx, gy);
            childClip = childHasClip ? childClip.intersected(ownClip) : ownClip;
            childHasClip = true;
            if (childClip.isEmpty()) {
                continue;
            }
        }

        // Push children in reverse sibling order so firstChild pops first (bottom-to-top stacking).
        NodeId child = h->lastChild;
        while (child.isValid()) {
            const NodeHot* const ch = m_nodes.hot(child);
            stack.push_back(FlattenFrame{child, gx, gy, combinedOpacity, childHasClip, childClip, frame.frontDone,
                                         /*isEndOfLayer=*/false, shownIn, drawnElsewhere, owner, keepsSize,
                                         keepsSizeGeometry});
            child = ch ? ch->prevSibling : NodeId{};
        }
    }
    PHOSPHOR_ZONE_VALUE(out.size());
}

std::size_t Scene::countRenderableDraws(std::pmr::memory_resource* scratchResource) const
{
    PHOSPHOR_ZONE_SCOPED_N("Scene::countRenderableDraws");
    if (!m_nodes.alive(m_root)) {
        return 0;
    }

    struct CountFrame
    {
        NodeId node;
        std::int32_t offsetX = 0;
        std::int32_t offsetY = 0;
        bool hasClip = false;
        RectI clipRect;
    };

    std::pmr::vector<CountFrame> stack(scratchResource ? scratchResource : std::pmr::new_delete_resource());
    stack.reserve(std::clamp<std::size_t>(m_nodes.size(), 64, 2048));
    stack.push_back(CountFrame{m_root, 0, 0, false, RectI{}});

    std::size_t count = 0;
    while (!stack.empty()) {
        const CountFrame frame = stack.back();
        stack.pop_back();

        const NodeHot* const h = m_nodes.hot(frame.node);
        if (!h || !hasNodeFlag(h->flags, NodeFlags::Enabled)) {
            continue;
        }

        const std::int32_t gx = frame.offsetX + h->localGeometry.x;
        const std::int32_t gy = frame.offsetY + h->localGeometry.y;
        const RectI globalGeom{gx, gy, h->localGeometry.width, h->localGeometry.height};

        if (isRenderableKind(h->kind)) {
            const RectI clippedGeom = frame.hasClip ? globalGeom.intersected(frame.clipRect) : globalGeom;
            if (!clippedGeom.isEmpty()) {
                ++count;
            }
        }

        bool childHasClip = frame.hasClip;
        RectI childClip = frame.clipRect;
        if (hasNodeFlag(h->flags, NodeFlags::ClipChildren)) {
            const RectI ownClip = childClipRect(*h, gx, gy);
            childClip = childHasClip ? childClip.intersected(ownClip) : ownClip;
            childHasClip = true;
            if (childClip.isEmpty()) {
                continue;
            }
        }

        NodeId child = h->lastChild;
        while (child.isValid()) {
            const NodeHot* const ch = m_nodes.hot(child);
            stack.push_back(CountFrame{child, gx, gy, childHasClip, childClip});
            child = ch ? ch->prevSibling : NodeId{};
        }
    }
    return count;
}

} // namespace Phosphor
