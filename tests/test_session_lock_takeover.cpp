// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

// A lock client that dies leaves the session locked, and the next lock client takes over the lock.

#include "SessionLockClients.h"

#include <ipc/OutputsIpcTarget.h>
#include <session/SessionManager.h>

#include <chrono>
#include <functional>

using namespace Phosphor;
using namespace Phosphor::LockTest;
using namespace std::chrono_literals;

namespace {

/// A backend that reports each page flip later, as KMS does.
class FlippingMockBackend final : public IBackend
{
public:
    explicit FlippingMockBackend(std::vector<OutputSpec> specs)
        : m_inner(std::move(specs))
    {
    }

    std::string_view name() const noexcept override
    {
        return "mock-flip";
    }

    [[nodiscard]] bool deliversAsyncPresentation() const noexcept override
    {
        return true;
    }

    bool start(Compositor& compositor) override
    {
        return m_inner.start(compositor);
    }

    void stop(Compositor& compositor) override
    {
        m_inner.stop(compositor);
    }

    bool setOutputPowerMode(OutputId, bool) override
    {
        return powerChangeWorks;
    }

    [[nodiscard]] bool supportsHardwareOutputPower(OutputId) const noexcept override
    {
        return hardwarePower;
    }

    [[nodiscard]] bool hasPendingPageFlip(OutputId) const noexcept override
    {
        return flipPending;
    }

    [[nodiscard]] bool applyOutputConfiguration(const std::vector<OutputConfigProposal>& proposals,
                                                bool commit) override
    {
        if (commit) {
            commits.insert(commits.end(), proposals.begin(), proposals.end());
        }
        return configurationWorks;
    }

    bool powerChangeWorks = true;
    bool hardwarePower = true;
    bool flipPending = false;
    bool configurationWorks = true;
    std::vector<OutputConfigProposal> commits;

private:
    HeadlessBackend m_inner;
};

/// Tell the compositor that each output has shown a locked frame.
void presentAll(Compositor& comp)
{
    for (const OutputId id : comp.outputs().ids()) {
        comp.sessionLock().onOutputPresented(id);
    }
}

/// A session manager that starts nothing. @p onLaunch says whether the start succeeds, and can lock the session.
std::unique_ptr<SessionManager> makeSessionManager(Compositor& comp, std::function<bool()> onLaunch,
                                                   std::chrono::milliseconds firstDelay = 1ms)
{
    SessionManagerOptions options;
    options.lockCommand = QStringList{QStringLiteral("mock-lock")};
    options.lockRestartDelay = firstDelay;
    options.processLauncher = [onLaunch = std::move(onLaunch)](const QStringList&, const QProcessEnvironment&,
                                                               const QString&) {
        return onLaunch();
    };
    auto manager = std::make_unique<SessionManager>(&comp, std::move(options));
    manager->start();
    return manager;
}

} // namespace

class TestSessionLockTakeover : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void testTakeover_data()
    {
        QTest::addColumn<int>("outputs");
        QTest::addColumn<bool>("confirmed");
        QTest::newRow("after locked") << 1 << true;
        QTest::newRow("before locked") << 1 << false;
        QTest::newRow("two outputs, after locked") << 2 << true;
        QTest::newRow("two outputs, before locked") << 2 << false;
    }

    /// Two clients die one after the other. The third one unlocks, and the window that opened during the lock gets the
    /// focus.
    void testTakeover()
    {
        QFETCH(const int, outputs);
        QFETCH(const bool, confirmed);
        Session s;
        QVERIFY(s.init(outputs, confirmed));
        LockScreen first;
        QVERIFY(first.lock(s.comp));
        QCOMPARE(first.confirmed, confirmed);
        QVERIFY(s.openNew());
        s.clearLogs();
        first.crash(s.comp);
        QVERIFY(s.comp.isSessionLocked());
        QVERIFY(s.comp.sessionLock().isOrphaned());

        LockScreen second;
        QVERIFY(second.lock(s.comp));
        QVERIFY(!second.finished);
        // The protocol allows `locked` only after each output shows a locked frame.
        QCOMPARE(second.confirmed, confirmed);
        second.crash(s.comp);
        QVERIFY(s.comp.isSessionLocked());
        // The black backdrop is a locked frame too.
        presentAll(s.comp);
        QVERIFY(!s.comp.sessionLock().hasPendingLockedOutputs());

        LockScreen third;
        QVERIFY(third.lock(s.comp));
        QVERIFY(third.confirmed);
        QVERIFY(!third.finished);
        QVERIFY(!s.comp.sessionLock().isOrphaned());
        QCOMPARE(s.comp.sessionLockSurfaces().ids().size(), std::size_t(outputs));
        s.useAllInput();
        third.client.pump(s.comp);
        QVERIFY(third.client.events.contains(QStringLiteral("key 30 1")));
        QCOMPARE(s.oldClient.events, QStringList());
        QCOMPARE(s.newClient.events, QStringList());
        QVERIFY(!s.newWindow->activated);

        third.unlock(s.comp);
        s.pump();
        QVERIFY(!s.comp.isSessionLocked());
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.newView));
        QVERIFY(s.newWindow->activated);

        // The next lock is a new one.
        LockScreen next;
        QVERIFY(next.lock(s.comp));
        next.crash(s.comp);
        QVERIFY(s.comp.isSessionLocked());
    }

    /// `locked` waits for a locked frame of each output, also for the client that takes over.
    void testTakeoverWaitsForTheLockedFrames()
    {
        Session s;
        QVERIFY(s.init(2, false));
        LockScreen first;
        QVERIFY(first.lock(s.comp));
        first.crash(s.comp);
        LockScreen second;
        QVERIFY(second.lock(s.comp));
        QVERIFY(!second.confirmed);
        s.comp.sessionLock().onOutputPresented(s.comp.outputs().ids().front());
        second.client.pump(s.comp);
        QVERIFY(!second.confirmed);
        presentAll(s.comp);
        second.client.pump(s.comp);
        QVERIFY(second.confirmed);
    }

    /// `locked` waits for the flip that shows the locked frame. The commit of the frame is not enough, because the
    /// output still shows the desktop then.
    void testLockWaitsForTheFlip()
    {
        Session s;
        QVERIFY(s.init(std::make_unique<FlippingMockBackend>(Session::outputSpecs(1))));
        const OutputId output = s.comp.outputs().ids().front();
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        const auto isConfirmed = [&]() {
            lock.client.pump(s.comp);
            return lock.confirmed;
        };
        // The flip of a frame from before the lock.
        s.comp.onBackendPageFlipped(output, 0, 1, 0, true);
        QVERIFY(!isConfirmed());
        s.comp.commitOutputFrame(output, 1, 16'000'000ULL);
        QVERIFY(!isConfirmed());
        // A flip of the cursor plane alone.
        s.comp.onBackendPageFlipped(output, 0, 2, 0, false);
        QVERIFY(!isConfirmed());
        // The backend drops the frame.
        s.comp.onBackendPageFlipDiscarded(output);
        s.comp.onBackendPageFlipped(output, 0, 3, 0, true);
        QVERIFY(!isConfirmed());
        s.comp.commitOutputFrame(output, 2, 32'000'000ULL);
        s.comp.onBackendPageFlipped(output, 0, 4, 0, true);
        QVERIFY(isConfirmed());
    }

    void testAnOutputThatTheLockKeepsDark_data()
    {
        QTest::addColumn<bool>("isClient");
        QTest::newRow("a command turns it off again") << false;
        QTest::newRow("a client turns it off again") << true;
    }

    /// Input, the idle time and commands leave it dark until the unlock.
    void testAnOutputThatTheLockKeepsDark()
    {
        QFETCH(const bool, isClient);
        Session s;
        auto owned = std::make_unique<FlippingMockBackend>(Session::outputSpecs(2));
        FlippingMockBackend* const backend = owned.get();
        QVERIFY(s.init(std::move(owned)));
        const std::vector<OutputId> outputs(s.comp.outputs().ids().begin(), s.comp.outputs().ids().end());
        const auto manager = makeSessionManager(s.comp, []() {
            return true;
        });
        manager->setIdleDpmsTimeoutSec(600);
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        s.comp.commitOutputFrame(outputs[0], 1, 16'000'000ULL);
        s.comp.onBackendPageFlipped(outputs[0], 0, 1, 0, true);
        const auto dropFrames = [&]() {
            for (int frame = 1; frame <= Compositor::MaxLockedFrameDiscards; ++frame) {
                lock.client.pump(s.comp);
                if (lock.confirmed) {
                    return false;
                }
                s.comp.commitOutputFrame(outputs[1], frame, frame * 16'000'000ULL);
                s.comp.onBackendPageFlipDiscarded(outputs[1]);
            }
            lock.client.pump(s.comp);
            return true;
        };
        // The output does not go off either, so it can still show the desktop.
        backend->powerChangeWorks = false;
        QVERIFY(dropFrames());
        QVERIFY(!lock.confirmed);
        backend->powerChangeWorks = true;
        QVERIFY(dropFrames());
        QVERIFY(lock.confirmed);
        const auto isLit = [&](int index) {
            return s.comp.outputs().hot(outputs[std::size_t(index)])->powerOn;
        };
        QVERIFY(isLit(0) && !isLit(1));
        std::uint64_t now = s.comp.currentMonotonicNs() + 2'000'000'000ULL;
        s.comp.setClockOverrideNs(now);

        // The end of the idle time turns only the other one on.
        s.comp.turnOutputsOffByIdle();
        QVERIFY(!isLit(0));
        s.comp.notifyUserActivity();
        s.comp.turnOutputsOnAfterIdle();
        QVERIFY(isLit(0) && !isLit(1));

        // An output that did not come on gets another try.
        QVERIFY(s.comp.turnOutputOff(outputs[0], /*wakesOnInput=*/true));
        backend->powerChangeWorks = false;
        s.comp.notifyUserActivity();
        backend->powerChangeWorks = true;
        s.comp.notifyUserActivity(); // Too early.
        QVERIFY(!isLit(0));
        s.comp.setClockOverrideNs(now += 2'000'000'000ULL);
        s.comp.notifyUserActivity();
        QVERIFY(isLit(0) && !isLit(1));

        // A command for all outputs, and then the lit one goes off.
        if (isClient) {
            QVERIFY(s.comp.setOutputPowerMode(outputs[1], false));
            s.comp.forgetOutputWake(outputs[1]);
        } else {
            QVERIFY(s.comp.turnOutputOff(outputs[1], /*wakesOnInput=*/false));
        }
        s.comp.notifyUserActivity();
        QVERIFY(!isLit(1));
        QVERIFY(s.comp.setOutputEnabled(outputs[0], false));
        QVERIFY(!isLit(1));
        QVERIFY(s.comp.setOutputEnabled(outputs[0], true));

        // The command came after the lock, so the unlock turns nothing on. The next input does.
        s.comp.setSessionLocked(false);
        QVERIFY(!isLit(1));
        s.comp.notifyUserActivity();
        QVERIFY(isLit(1));
    }

    /// An output whose frames all fail must not keep the lock from the confirmation. The user could not unlock.
    void testOutputThatDropsEachFrame()
    {
        Session s;
        auto owned = std::make_unique<FlippingMockBackend>(Session::outputSpecs(2));
        FlippingMockBackend* const backend = owned.get();
        QVERIFY(s.init(std::move(owned)));
        const std::vector<OutputId> outputs(s.comp.outputs().ids().begin(), s.comp.outputs().ids().end());
        const auto manager = makeSessionManager(s.comp, []() {
            return true;
        });
        manager->setIdleDpmsTimeoutSec(600);
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        s.comp.commitOutputFrame(outputs[0], 1, 16'000'000ULL);
        s.comp.onBackendPageFlipped(outputs[0], 0, 1, 0, true);
        const auto dropFrames = [&]() {
            for (int frame = 1; frame <= Compositor::MaxLockedFrameDiscards; ++frame) {
                lock.client.pump(s.comp);
                if (lock.confirmed) {
                    return false;
                }
                s.comp.commitOutputFrame(outputs[1], frame, frame * 16'000'000ULL);
                s.comp.onBackendPageFlipDiscarded(outputs[1]);
            }
            lock.client.pump(s.comp);
            return true;
        };
        // The output does not go off either, so it can still show the desktop.
        backend->powerChangeWorks = false;
        QVERIFY(dropFrames());
        QVERIFY(!lock.confirmed);
        backend->powerChangeWorks = true;
        QVERIFY(dropFrames());
        QVERIFY(lock.confirmed);
        // The output can still show the desktop, so it is off until the unlock.
        QVERIFY(s.comp.outputs().hot(outputs[0])->powerOn);
        QVERIFY(!s.comp.outputs().hot(outputs[1])->powerOn);
        s.comp.notifyUserActivity(); // Input wakes only the other dark ones.
        QVERIFY(!s.comp.outputs().hot(outputs[1])->powerOn);
        // An output that does not come on at the unlock comes on when the user does something later.
        backend->powerChangeWorks = false;
        s.comp.setSessionLocked(false);
        QVERIFY(!s.comp.outputs().hot(outputs[1])->powerOn);
        // The idle timeout comes in between, and the output does not come on after that either.
        backend->powerChangeWorks = true;
        std::uint64_t now = s.comp.currentMonotonicNs();
        s.comp.idle().notifyUserActivity(now);
        now += 601'000'000'000ULL;
        s.comp.setClockOverrideNs(now);
        s.comp.idle().advanceTimers(now);
        QVERIFY(!s.comp.outputs().hot(outputs[0])->powerOn);
        backend->powerChangeWorks = false;
        s.comp.notifyUserActivity();
        QVERIFY(!s.comp.outputs().hot(outputs[0])->powerOn);
        QVERIFY(!s.comp.outputs().hot(outputs[1])->powerOn);
        s.comp.setClockOverrideNs(now += 1'000'000'000ULL);
        s.comp.notifyUserActivity();
        // At most one try per second.
        backend->powerChangeWorks = true;
        s.comp.setClockOverrideNs(now += 999'999'999ULL);
        s.comp.notifyUserActivity();
        QVERIFY(!s.comp.outputs().hot(outputs[1])->powerOn);
        s.comp.setClockOverrideNs(now += 1);
        s.comp.notifyUserActivity();
        QVERIFY(s.comp.outputs().hot(outputs[1])->powerOn);
        // The idle resume of the other output failed too.
        QVERIFY(s.comp.outputs().hot(outputs[0])->powerOn);
    }

    void testOutputThatGetsNoFrame_data()
    {
        QTest::addColumn<bool>("hardwarePower");
        QTest::newRow("a flip is in flight") << true;
        QTest::newRow("no hardware power") << false;
    }

    /// An output that goes off for the lock can show the desktop until the hardware is off, or until it shows black.
    void testOutputThatGetsNoFrame()
    {
        QFETCH(const bool, hardwarePower);
        Session s;
        auto owned = std::make_unique<FlippingMockBackend>(Session::outputSpecs(1));
        FlippingMockBackend* const backend = owned.get();
        backend->hardwarePower = hardwarePower;
        QVERIFY(s.init(std::move(owned)));
        const OutputId output = s.comp.outputs().ids().front();
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        backend->flipPending = hardwarePower;
        const std::uint64_t start = s.comp.currentMonotonicNs();
        for (std::uint64_t t = 0; t <= Compositor::MaxLockedFrameFailureNs; t += Second / 2) {
            QVERIFY(s.comp.outputs().hot(output)->powerOn);
            s.comp.setClockOverrideNs(start + t);
            s.comp.onOutputFrameFailed(output);
        }
        QVERIFY(!s.comp.outputs().hot(output)->powerOn);
        lock.client.pump(s.comp);
        QVERIFY(!lock.confirmed);
        if (hardwarePower) {
            backend->flipPending = false;
            s.comp.onHardwareOutputPoweredOff(output);
        } else {
            s.comp.commitOutputFrame(output, 1, 16'000'000ULL);
            s.comp.onBackendPageFlipped(output, 0, 1, 0, true);
        }
        lock.client.pump(s.comp);
        QVERIFY(lock.confirmed);
        s.comp.setSessionLocked(false);
        QVERIFY(s.comp.outputs().hot(output)->powerOn);
    }

    /// An output that IPC sets off goes off in the hardware too. Without that, it still shows the desktop after
    /// `locked`.
    void testOutputThatIpcSetsOff()
    {
        Session s;
        auto owned = std::make_unique<FlippingMockBackend>(Session::outputSpecs(2));
        FlippingMockBackend* const backend = owned.get();
        QVERIFY(s.init(std::move(owned)));
        const std::vector<OutputId> outputs(s.comp.outputs().ids().begin(), s.comp.outputs().ids().end());
        const QString name = QString::fromStdString(s.comp.outputs().cold(outputs[1])->name);
        OutputsIpcTarget target(&s.comp, nullptr, nullptr);
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        s.comp.commitOutputFrame(outputs[0], 1, 16'000'000ULL);
        s.comp.onBackendPageFlipped(outputs[0], 0, 1, 0, true);
        backend->commits.clear();

        // The hardware refuses, so the output can still show the desktop and the lock waits for it.
        backend->configurationWorks = false;
        QVERIFY(!target.setEnabled(name, false));
        QVERIFY(s.comp.outputs().hot(outputs[1])->enabled);
        lock.client.pump(s.comp);
        QVERIFY(!lock.confirmed);

        backend->configurationWorks = true;
        backend->commits.clear();
        QVERIFY(target.setEnabled(name, false));
        QCOMPARE(backend->commits.size(), std::size_t{1});
        QCOMPARE(backend->commits.front().output, outputs[1]);
        QVERIFY(!backend->commits.front().enabled);
        QVERIFY(!s.comp.outputs().hot(outputs[1])->enabled);
        lock.client.pump(s.comp);
        QVERIFY(lock.confirmed);

        // No change, so no modeset.
        QVERIFY(target.setEnabled(name, false));
        QCOMPARE(backend->commits.size(), std::size_t{1});
        QVERIFY(target.setEnabled(name, true));
        QCOMPARE(backend->commits.size(), std::size_t{2});
        QVERIFY(backend->commits.back().enabled);
        QVERIFY(s.comp.outputs().hot(outputs[1])->enabled);
    }

    void testAClientThatGivesUp()
    {
        Session s;
        QVERIFY(s.init(1, false));
        // The first client can cancel its own lock before `locked`.
        LockScreen canceled;
        QVERIFY(canceled.lock(s.comp));
        canceled.giveUp(s.comp);
        QVERIFY(!s.comp.isSessionLocked());

        LockScreen first;
        QVERIFY(first.lock(s.comp));
        first.crash(s.comp);
        // A client that took over cannot. Its lock surfaces give the outputs back.
        LockScreen second;
        QVERIFY(second.lock(s.comp));
        second.giveUp(s.comp);
        QVERIFY(s.comp.isSessionLocked());
        QVERIFY(s.comp.sessionLock().isOrphaned());
        LockScreen third;
        QVERIFY(third.lock(s.comp));
        QVERIFY(!third.finished);
        QCOMPARE(wl_display_get_error(third.client.display), 0);
    }

    /// The first client lives and does not answer. It keeps the lock.
    void testLiveClientKeepsTheLock()
    {
        Session s;
        QVERIFY(s.init());
        LockScreen first;
        QVERIFY(first.lock(s.comp));
        const SurfaceId keyboard = s.comp.input().keyboardFocus();
        QVERIFY(keyboard.isValid());
        {
            LockScreen second;
            QVERIFY(second.lock(s.comp));
            QVERIFY(second.finished);
            QVERIFY(!second.confirmed);
            QCOMPARE(s.comp.input().keyboardFocus(), keyboard);
            second.crash(s.comp);
        }
        QVERIFY(!s.comp.sessionLock().isOrphaned());
        QCOMPARE(s.comp.input().keyboardFocus(), keyboard);
        first.unlock(s.comp);
        QVERIFY(!s.comp.isSessionLocked());
    }

    /// An output that comes while there is no lock client is black, and the next client covers it.
    void testOutputComesInBetween()
    {
        Session s;
        QVERIFY(s.init());
        LockScreen first;
        QVERIFY(first.lock(s.comp));
        first.crash(s.comp);
        QVERIFY(s.comp.addOutput(OutputSpec{.name = "OUT-2", .width = 1280, .height = 720, .x = 1280}).isValid());
        LockScreen second;
        QVERIFY(second.lock(s.comp));
        QVERIFY(second.confirmed);
        QCOMPARE(second.client.outputs.size(), std::size_t{2});
        QCOMPARE(s.comp.sessionLockSurfaces().ids().size(), std::size_t{2});
        second.unlock(s.comp);
        QVERIFY(!s.comp.isSessionLocked());
    }

    /// The lock command runs again until a lock client takes over, and not after that.
    void testLockCommandRunsAgain()
    {
        Session s;
        QVERIFY(s.init());
        LockScreen first;
        LockScreen second;
        int launches = 0;
        const auto manager = makeSessionManager(s.comp, [&]() {
            // The first starts fail, as with a shell that needs some seconds to come back.
            if (++launches == 3) {
                second.lock(s.comp);
            }
            return launches != 2;
        });
        QVERIFY(first.lock(s.comp));
        QVERIFY(manager->requestLock());
        QCOMPARE(launches, 0);
        first.crash(s.comp);
        QTRY_VERIFY(second.confirmed);
        QTest::qWait(50);
        QCOMPARE(launches, 3);
        QVERIFY(manager->requestLock());
        QCOMPARE(launches, 3);
        second.unlock(s.comp);
        QVERIFY(!manager->isSessionLocked());
    }

    /// The starts have a limit. After it, a request starts the lock command again, and says whether that worked.
    void testLockCommandHasALimit()
    {
        Session s;
        QVERIFY(s.init());
        int launches = 0;
        bool starts = true;
        const auto manager = makeSessionManager(s.comp, [&]() {
            ++launches;
            return starts;
        });
        LockScreen first;
        QVERIFY(first.lock(s.comp));
        first.crash(s.comp);
        QTRY_COMPARE(launches, SessionManager::MaxLockRestarts);
        QTest::qWait(100);
        QCOMPARE(launches, SessionManager::MaxLockRestarts);
        QVERIFY(s.comp.isSessionLocked());

        starts = false;
        QVERIFY(!manager->requestLock());
        QCOMPARE(launches, SessionManager::MaxLockRestarts + 1);
        starts = true;
        QVERIFY(manager->requestLock());
        QTRY_COMPARE(launches, 2 * SessionManager::MaxLockRestarts + 2);
    }

    /// A lock client that dies each time it starts does not start without end.
    void testClientThatDiesEachTime()
    {
        Session s;
        QVERIFY(s.init());
        int launches = 0;
        const auto manager = makeSessionManager(s.comp, [&]() {
            ++launches;
            LockScreen broken;
            broken.lock(s.comp);
            broken.crash(s.comp);
            return true;
        });
        LockScreen first;
        QVERIFY(first.lock(s.comp));
        first.crash(s.comp);
        QTRY_COMPARE(launches, SessionManager::MaxLockRestarts);
        QTest::qWait(100);
        QCOMPARE(launches, SessionManager::MaxLockRestarts);
        QVERIFY(s.comp.isSessionLocked());
    }

    /// After the last start, the user starts a lock client by hand. The lock command runs again when that client dies.
    void testClientOfTheUserAfterTheLimit()
    {
        Session s;
        QVERIFY(s.init());
        int launches = 0;
        const auto manager = makeSessionManager(s.comp, [&]() {
            ++launches;
            return true;
        });
        LockScreen first;
        QVERIFY(first.lock(s.comp));
        first.crash(s.comp);
        QTRY_COMPARE(launches, SessionManager::MaxLockRestarts);
        QTRY_COMPARE(manager->lockRestarts(), 0);
        LockScreen byHand;
        QVERIFY(byHand.lock(s.comp));
        QVERIFY(!byHand.finished);
        byHand.crash(s.comp);
        QTRY_COMPARE(launches, 2 * SessionManager::MaxLockRestarts);
    }

    /// The lock client dies while no session manager runs.
    void testStartWithNoLockClient()
    {
        Session s;
        QVERIFY(s.init());
        LockScreen first;
        QVERIFY(first.lock(s.comp));
        first.crash(s.comp);
        int launches = 0;
        const auto manager = makeSessionManager(s.comp, [&]() {
            ++launches;
            return true;
        });
        QCOMPARE(launches, 0);
        QTRY_VERIFY(launches > 0);
    }

    /// A lock client that took over and worked for a time gets all the starts again when it dies.
    void testClientThatWorkedForATime()
    {
        Session s;
        QVERIFY(s.init());
        LockScreen first;
        LockScreen second;
        int launches = 0;
        const auto manager = makeSessionManager(s.comp, [&]() {
            // Only the last start works.
            if (++launches == SessionManager::MaxLockRestarts) {
                second.lock(s.comp);
            }
            return true;
        });
        QVERIFY(first.lock(s.comp));
        first.crash(s.comp);
        QTRY_VERIFY(second.confirmed);
        QCOMPARE(manager->lockRestarts(), SessionManager::MaxLockRestarts);
        QTRY_COMPARE(manager->lockRestarts(), 0);
        QVERIFY(!s.comp.sessionLock().isOrphaned());
        second.crash(s.comp);
        QTRY_COMPARE(launches, 2 * SessionManager::MaxLockRestarts);
    }

    /// The machine can sleep without a lock client, because the session is locked. After the sleep, the lock command
    /// runs at once.
    void testSleepInBetween()
    {
        Session s;
        QVERIFY(s.init());
        int launches = 0;
        const auto manager = makeSessionManager(
            s.comp,
            [&]() {
                ++launches;
                return true;
            },
            1h);
        LockScreen first;
        QVERIFY(first.lock(s.comp));
        first.crash(s.comp);
        manager->handlePrepareForSleep(true);
        QVERIFY(!manager->isWaitingForSleepLock());
        QCOMPARE(launches, 0);
        manager->handlePrepareForSleep(false);
        QCOMPARE(launches, 1);
        QVERIFY(s.comp.isSessionLocked());
    }

    /// The sleep waits for the locked frames, also when the lock client died before them.
    void testSleepWaitsForTheLockedFrames()
    {
        Session s;
        QVERIFY(s.init(1, false));
        const auto manager = makeSessionManager(
            s.comp,
            []() {
                return true;
            },
            1h);
        LockScreen first;
        QVERIFY(first.lock(s.comp));
        first.crash(s.comp);
        manager->handlePrepareForSleep(true);
        QVERIFY(manager->isWaitingForSleepLock());
        presentAll(s.comp);
        QVERIFY(!manager->isWaitingForSleepLock());
        QVERIFY(s.comp.isSessionLocked());
    }
};

QTEST_GUILESS_MAIN(TestSessionLockTakeover)
#include "test_session_lock_takeover.moc"
