// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <core/CommitQueue.h>
#include <core/Compositor.h>

#include <QByteArray>
#include <QTemporaryDir>
#include <QTest>

#include <sys/stat.h>
#include <vector>

using namespace Phosphor;

namespace {

class ScopedRuntimeDir
{
public:
    ScopedRuntimeDir()
        : m_dir(QStringLiteral("/tmp/phosphor-cq-XXXXXX"))
    {
        if (m_dir.isValid()) {
            const QByteArray path = m_dir.path().toUtf8();
            ::chmod(path.constData(), 0700);
            m_hadPrev = qEnvironmentVariableIsSet("XDG_RUNTIME_DIR");
            m_prev = qgetenv("XDG_RUNTIME_DIR");
            qputenv("XDG_RUNTIME_DIR", path);
        }
    }

    ~ScopedRuntimeDir()
    {
        if (m_hadPrev) {
            qputenv("XDG_RUNTIME_DIR", m_prev);
        } else {
            qunsetenv("XDG_RUNTIME_DIR");
        }
    }

    [[nodiscard]] bool isValid() const noexcept
    {
        return m_dir.isValid();
    }

private:
    QTemporaryDir m_dir;
    QByteArray m_prev;
    bool m_hadPrev = false;
};

} // namespace

class TestCommitQueue : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void fifoOrderingRefCountedLocksAndQueueCap()
    {
        CommitQueueManager mgr;
        const SurfaceId surf = SurfaceId::pack(1, 1);

        SurfaceStateSnapshot snap1;
        snap1.xdgState.hasAckedSerial = true;
        snap1.xdgState.ackedSerial = 101;
        snap1.xdgState.hasWindowGeometry = true;
        snap1.xdgState.windowGeometry = RectI{0, 0, 800, 600};

        SurfaceStateSnapshot snap2;
        snap2.xdgState.hasAckedSerial = true;
        snap2.xdgState.ackedSerial = 102;
        snap2.xdgState.hasWindowGeometry = true;
        snap2.xdgState.windowGeometry = RectI{0, 0, 1000, 700};

        // Commit 1 starts locked (2 locks: e.g. fence + layout transaction).
        // Commit 2 starts unlocked, but must wait behind Commit 1 in FIFO order.
        const CommitId c1 = mgr.enqueue(surf, std::move(snap1), 2);
        const CommitId c2 = mgr.enqueue(surf, std::move(snap2), 0);

        QCOMPARE(mgr.pendingCount(surf), std::size_t{2});
        QCOMPARE(mgr.lockCount(c1), 2u);
        QCOMPARE(mgr.lockCount(c2), 0u);
        QVERIFY(!mgr.unlock(c2)); // unlocking an already-unlocked commit returns false

        std::vector<std::uint32_t> appliedSerials;
        std::vector<RectI> appliedGeoms;
        auto onApply = [&](SurfaceId, SurfaceStateSnapshot&& s) {
            appliedSerials.push_back(s.xdgState.ackedSerial);
            appliedGeoms.push_back(s.xdgState.windowGeometry);
        };

        // Neither applies while c1 has locks.
        QCOMPARE(mgr.drainReady(onApply), std::size_t{0});
        QVERIFY(mgr.unlock(c1));
        QCOMPARE(mgr.lockCount(c1), 1u);
        QCOMPARE(mgr.drainReady(onApply), std::size_t{0});

        // Releasing the final lock on c1 drains both c1 and c2 in exact FIFO order,
        // preserving each commit's isolated extension snapshot.
        QVERIFY(mgr.unlock(c1));
        QVERIFY(!mgr.unlock(c1)); // already at 0
        QCOMPARE(mgr.drainReady(onApply), std::size_t{2});
        QCOMPARE(appliedSerials.size(), std::size_t{2});
        QCOMPARE(appliedSerials[0], 101u);
        QCOMPARE(appliedSerials[1], 102u);
        QCOMPARE(appliedGeoms[0], (RectI{0, 0, 800, 600}));
        QCOMPARE(appliedGeoms[1], (RectI{0, 0, 1000, 700}));
        QCOMPARE(mgr.pendingCount(surf), std::size_t{0});

        // Enqueuing beyond MaxPendingCommitsPerSurface fails cleanly.
        for (std::size_t i = 0; i < CommitQueueManager::MaxPendingCommitsPerSurface; ++i) {
            QVERIFY(mgr.enqueue(surf, SurfaceStateSnapshot{}, 1).isValid());
        }
        QVERIFY(!mgr.enqueue(surf, SurfaceStateSnapshot{}, 1).isValid());
    }

    void synchronizedSubsurfaceUnlocksOnParentCommitDesyncAndTeardown()
    {
        ScopedRuntimeDir runtimeDir;
        QVERIFY(runtimeDir.isValid());

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>()));

        const SurfaceId parent = comp.createSurface(nullptr);
        const SurfaceId child = comp.createSurface(nullptr);
        const SubsurfaceId sub = comp.createSubsurface(child, parent, nullptr);
        QVERIFY(sub.isValid());
        QVERIFY(comp.isEffectivelySynchronized(child));

        // Queue a buffer scale change on the synchronized child surface.
        comp.surfaces().cold(child)->pending.bufferScale = 2;
        comp.surfaces().cold(child)->pending.scaleChanged = true;
        QVERIFY(comp.commitSurface(child));

        // Child commit must remain queued until parent commits.
        QCOMPARE(comp.commitQueues().pendingCount(child), std::size_t{1});
        QCOMPARE(comp.surfaces().hot(child)->committed.bufferScale, 1);

        // Committing the parent unlocks and drains the synchronized child commit.
        QVERIFY(comp.commitSurface(parent));
        QCOMPARE(comp.commitQueues().pendingCount(child), std::size_t{0});
        QCOMPARE(comp.surfaces().hot(child)->committed.bufferScale, 2);

        // Queue another locked commit, then switch to desync via setSubsurfaceSync():
        // switching from synchronized to desynchronized must immediately unlock & drain it.
        comp.surfaces().cold(child)->pending.bufferScale = 3;
        comp.surfaces().cold(child)->pending.scaleChanged = true;
        QVERIFY(comp.commitSurface(child));
        QCOMPARE(comp.commitQueues().pendingCount(child), std::size_t{1});
        QCOMPARE(comp.surfaces().hot(child)->committed.bufferScale, 2);

        comp.setSubsurfaceSync(sub, false);
        QVERIFY(!comp.isEffectivelySynchronized(child));
        QCOMPARE(comp.commitQueues().pendingCount(child), std::size_t{0});
        QCOMPARE(comp.surfaces().hot(child)->committed.bufferScale, 3);

        // Switch back to sync, queue a commit, and verify destroySubsurface unmaps and unlocks.
        comp.setSubsurfaceSync(sub, true);
        comp.surfaces().cold(child)->pending.bufferScale = 4;
        comp.surfaces().cold(child)->pending.scaleChanged = true;
        QVERIFY(comp.commitSurface(child));
        QCOMPARE(comp.commitQueues().pendingCount(child), std::size_t{1});

        comp.destroySubsurface(sub);
        QCOMPARE(comp.commitQueues().pendingCount(child), std::size_t{0});
        QCOMPARE(comp.surfaces().hot(child)->committed.bufferScale, 4);
        QVERIFY(!comp.surfaces().hot(child)->committed.mapped);

        // Re-create a subsurface and verify destroying parent cleanly detaches child and keeps it unmapped.
        const SubsurfaceId sub2 = comp.createSubsurface(child, parent, nullptr);
        QVERIFY(sub2.isValid());
        const BufferId buf = comp.buffers().emplace(BufferHot{64, 64, 256, 0, true}, BufferCold{nullptr});
        QVERIFY(buf.isValid());
        comp.surfaces().cold(child)->pending.bufferAttached = true;
        comp.surfaces().cold(child)->pending.buffer = buf;
        QVERIFY(comp.commitSurface(child));
        QCOMPARE(comp.commitQueues().pendingCount(child), std::size_t{1});

        comp.destroySurface(parent);
        QVERIFY(comp.surfaces().alive(child));
        QVERIFY(comp.scene().isAlive(comp.surfaces().hot(child)->containerNode));
        QVERIFY(!comp.isEffectivelySynchronized(child));
        // Orphaned subsurface must NOT become enabled in the scene even after its queued commit drains.
        QVERIFY(!hasNodeFlag(comp.scene().hot(comp.surfaces().hot(child)->containerNode)->flags, NodeFlags::Enabled));
        QVERIFY(!hasNodeFlag(comp.scene().hot(comp.surfaces().hot(child)->contentNode)->flags, NodeFlags::Enabled));
    }

    void unmappedParentSubsurfaceHidesNestedChildSubsurface()
    {
        ScopedRuntimeDir runtimeDir;
        QVERIFY(runtimeDir.isValid());

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>()));

        const SurfaceId root = comp.createSurface(nullptr);
        const XdgSurfaceId rootXdg = comp.createXdgSurface(root, nullptr);
        const XdgToplevelId rootTl = comp.createXdgToplevel(rootXdg, nullptr);
        QVERIFY(rootTl.isValid());

        const SurfaceId mid = comp.createSurface(nullptr);
        const SurfaceId leaf = comp.createSurface(nullptr);
        const SubsurfaceId midSub = comp.createSubsurface(mid, root, nullptr);
        const SubsurfaceId leafSub = comp.createSubsurface(leaf, mid, nullptr);
        QVERIFY(midSub.isValid());
        QVERIFY(leafSub.isValid());

        const BufferId buf = comp.buffers().emplace(BufferHot{64, 64, 256, 0, true}, BufferCold{nullptr});
        QVERIFY(buf.isValid());

        // Map root (configured toplevel) and leaf, but leave mid unmapped:
        // only root should appear in flattenAll(); leaf must be hidden under mid's disabled containerNode.
        comp.surfaces().cold(root)->pending.xdgState.hasAckedSerial = true;
        comp.surfaces().cold(root)->pending.xdgState.ackedSerial = 1;
        comp.surfaces().cold(root)->pending.bufferAttached = true;
        comp.surfaces().cold(root)->pending.buffer = buf;

        comp.surfaces().cold(leaf)->pending.bufferAttached = true;
        comp.surfaces().cold(leaf)->pending.buffer = buf;
        QVERIFY(comp.commitSurface(leaf));
        QVERIFY(comp.commitSurface(mid));
        QVERIFY(comp.commitSurface(root));

        comp.tickFrame(1);
        QCOMPARE(comp.lastFlattenedDrawCount(), std::size_t{1});

        // Map mid: root, mid, and leaf all become visible.
        comp.surfaces().cold(mid)->pending.bufferAttached = true;
        comp.surfaces().cold(mid)->pending.buffer = buf;
        QVERIFY(comp.commitSurface(mid));
        QVERIFY(comp.commitSurface(root));

        comp.tickFrame(2);
        QCOMPARE(comp.lastFlattenedDrawCount(), std::size_t{3});

        // Unmap mid with a null buffer: leaf is hidden again.
        comp.surfaces().cold(mid)->pending.bufferAttached = true;
        comp.surfaces().cold(mid)->pending.buffer = {};
        QVERIFY(comp.commitSurface(mid));
        QVERIFY(comp.commitSurface(root));

        comp.tickFrame(3);
        QCOMPARE(comp.lastFlattenedDrawCount(), std::size_t{1});
    }

    void bufferDamageInverseTransform90And270()
    {
        ScopedRuntimeDir runtimeDir;
        QVERIFY(runtimeDir.isValid());

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>()));

        const SurfaceId surf = comp.createSurface(nullptr);
        // 50x100 buffer rotated 90 degrees CCW -> 100x50 surface.
        // Buffer bottom-left (0, 90, 5, 10) maps to surface top-left (0, 0, 10, 5).
        const BufferId buf = comp.buffers().emplace(BufferHot{50, 100, 200, 0, true}, BufferCold{nullptr});
        auto* sc = comp.surfaces().cold(surf);
        sc->pending.bufferAttached = true;
        sc->pending.buffer = buf;
        sc->pending.bufferTransform = 1; // WL_OUTPUT_TRANSFORM_90
        sc->pending.transformChanged = true;
        sc->pending.bufferDamage.add(RectI{0, 90, 5, 10});
        QVERIFY(comp.commitSurface(surf));

        QCOMPARE(comp.surfaces().hot(surf)->committed.surfaceWidth, 100);
        QCOMPARE(comp.surfaces().hot(surf)->committed.surfaceHeight, 50);
        QCOMPARE(comp.surfaces().cold(surf)->committedRegions.accumulatedDamage.extents(), (RectI{0, 0, 10, 5}));

        // 270 degrees CCW: buffer top-right (45, 0, 5, 10) maps to surface top-left (0, 0, 10, 5).
        sc->committedRegions.accumulatedDamage.clear();
        sc->pending.bufferTransform = 3; // WL_OUTPUT_TRANSFORM_270
        sc->pending.transformChanged = true;
        sc->pending.bufferDamage.add(RectI{45, 0, 5, 10});
        QVERIFY(comp.commitSurface(surf));
        QCOMPARE(comp.surfaces().cold(surf)->committedRegions.accumulatedDamage.extents(), (RectI{0, 0, 10, 5}));
    }
};

QTEST_GUILESS_MAIN(TestCommitQueue)
#include "test_commit_queue.moc"
