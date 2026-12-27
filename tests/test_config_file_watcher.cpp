// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

// ConfigFileWatcher: when it reloads the config file, with the session unlocked, locked and between the two, and after
// a write at a chosen moment of a load.

#include <config/ConfigFileWatcher.h>

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QIODevice>
#include <QSaveFile>
#include <QString>
#include <QTemporaryDir>
#include <QTest>

#include <cstdio>
#include <functional>
#include <memory>
#include <utility>

using namespace Phosphor;

namespace {

/// Longer than the reload delay and the time that a file event needs.
constexpr int kSettleMs = 500;

/// A config file in a directory of its own, the watcher, and the state that its hooks read.
struct Fixture
{
    QTemporaryDir dir;
    QString path = dir.filePath(QStringLiteral("phosphor/config.json"));
    bool enabled = true;
    bool turnsOn = false;
    ConfigWatchLock lock = ConfigWatchLock::Unlocked;
    int reloads = 0;
    int reloadsWhileLocked = 0;
    ConfigFileFingerprint loaded;
    /// Runs one time, in the next load, after the load took the fingerprint and read the file.
    std::function<void()> duringLoad;
    std::unique_ptr<ConfigFileWatcher> watcher;

    void load()
    {
        loaded = ConfigFileFingerprint::read(path);
        if (const std::function<void()> action = std::exchange(duringLoad, {})) {
            action();
        }
        if (watcher) {
            watcher->onLoaded();
        }
    }

    void startWatcher()
    {
        ConfigFileWatcherHooks hooks;
        hooks.enabled = [this]() {
            return enabled;
        };
        hooks.turnsOn = [this]() {
            return turnsOn;
        };
        hooks.lock = [this]() {
            return lock;
        };
        hooks.loaded = [this]() {
            return loaded;
        };
        hooks.reload = [this]() {
            ++reloads;
            reloadsWhileLocked += lock == ConfigWatchLock::Unlocked ? 0 : 1;
            load();
        };
        watcher = std::make_unique<ConfigFileWatcher>(path, std::move(hooks));
    }

    /// Append to the file, so that its size changes too.
    [[nodiscard]] bool change() const
    {
        QFile file(path);
        return QDir().mkpath(dir.filePath(QStringLiteral("phosphor")))
            && file.open(QIODevice::WriteOnly | QIODevice::Append) && file.write(" ") == 1;
    }

    void setLocked(bool locked)
    {
        lock = locked ? ConfigWatchLock::Locked : ConfigWatchLock::Unlocked;
        watcher->onSessionLockedChanged(locked);
    }
};

} // namespace

class TestConfigFileWatcher : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void init();
    void cleanup();

    void reloadsOnceForSeveralChanges();
    void reloadsWhenTheDirectoryAppears();
    void reloadsWhenSymlinkTargetIsReplacedOrRetargeted();
    void changeWhileLockedReloadsOnceAfterUnlock();
    void lockDuringTheDelayPostponesTheReload();
    void failedLockStillReloads();
    void unlockWithoutChangeDoesNotReload();
    void loadWhileLockedCountsAsLoaded();
    void disabledWatchDoesNotReloadAfterUnlock();
    void aFileThatTurnsTheWatchOnReloads();
    void stopEndsTheReloads();
    void writeDuringALoadReloadsOnceMore();
    void writeDuringALoadWhileLockedReloadsAfterUnlock();
    void writeBeforeTheWatcherStartsReloadsOnce();
    void writeBeforeALoadDoesNotReload();

private:
    std::unique_ptr<Fixture> m_f;
};

void TestConfigFileWatcher::init()
{
    m_f = std::make_unique<Fixture>();
    QVERIFY(m_f->dir.isValid());
    const char* const name = QTest::currentTestFunction();
    if (qstrcmp(name, "reloadsWhenSymlinkTargetIsReplacedOrRetargeted") == 0) {
        return;
    }
    if (qstrcmp(name, "reloadsWhenTheDirectoryAppears") != 0) {
        QVERIFY(m_f->change());
    }
    m_f->load();
    if (qstrcmp(name, "writeBeforeTheWatcherStartsReloadsOnce") == 0) {
        QVERIFY(m_f->change());
    }
    m_f->startWatcher();
}

void TestConfigFileWatcher::cleanup()
{
    QCOMPARE(m_f->reloadsWhileLocked, 0);
    m_f.reset();
}

void TestConfigFileWatcher::reloadsOnceForSeveralChanges()
{
    QVERIFY(m_f->change());
    QTest::qWait(20);
    QVERIFY(m_f->change());
    QTRY_COMPARE(m_f->reloads, 1);
    QTest::qWait(kSettleMs);
    QCOMPARE(m_f->reloads, 1);
}

void TestConfigFileWatcher::reloadsWhenTheDirectoryAppears()
{
    QVERIFY(m_f->change());
    QTRY_COMPARE(m_f->reloads, 1);
    // The watch moved from the ancestor to the file.
    QVERIFY(m_f->change());
    QTRY_COMPARE(m_f->reloads, 2);
}

void TestConfigFileWatcher::reloadsWhenSymlinkTargetIsReplacedOrRetargeted()
{
    const QString configDir = m_f->dir.filePath(QStringLiteral("phosphor"));
    const QString targetsDir = m_f->dir.filePath(QStringLiteral("targets"));
    QVERIFY(QDir().mkpath(configDir));
    QVERIFY(QDir().mkpath(targetsDir));

    const QString targetA = targetsDir + QStringLiteral("/a.json");
    const QString targetB = targetsDir + QStringLiteral("/b.json");
    const auto writeAtomic = [](const QString& filePath, const QByteArray& content) {
        QSaveFile file(filePath);
        return file.open(QIODevice::WriteOnly) && file.write(content) == content.size() && file.commit();
    };
    const auto appendByte = [](const QString& filePath) {
        QFile file(filePath);
        return file.open(QIODevice::WriteOnly | QIODevice::Append) && file.write(" ") == 1;
    };

    QVERIFY(writeAtomic(targetA, "v1"));
    QVERIFY(writeAtomic(targetB, "v3-target-b"));
    QVERIFY(QFile::link(targetA, m_f->path));
    m_f->load();
    m_f->startWatcher();

    // Atomic replacement of the symlink target in another directory replaces the inode and re-arms the watch.
    QVERIFY(writeAtomic(targetA, "v2-replaced"));
    QTRY_COMPARE(m_f->reloads, 1);
    QTest::qWait(kSettleMs);
    QCOMPARE(m_f->reloads, 1);

    QVERIFY(appendByte(targetA));
    QTRY_COMPARE(m_f->reloads, 2);
    QTest::qWait(kSettleMs);
    QCOMPARE(m_f->reloads, 2);

    // Atomic symlink retargeting follows the new target and watches subsequent edits there.
    const QString tmpLink = m_f->path + QStringLiteral(".tmp");
    QVERIFY(QFile::link(targetB, tmpLink));
    QCOMPARE(std::rename(QFile::encodeName(tmpLink).constData(), QFile::encodeName(m_f->path).constData()), 0);
    QTRY_COMPARE(m_f->reloads, 3);
    QTest::qWait(kSettleMs);
    QCOMPARE(m_f->reloads, 3);

    QVERIFY(appendByte(targetB));
    QTRY_COMPARE(m_f->reloads, 4);
    QTest::qWait(kSettleMs);
    QCOMPARE(m_f->reloads, 4);
}

void TestConfigFileWatcher::changeWhileLockedReloadsOnceAfterUnlock()
{
    m_f->setLocked(true);
    QVERIFY(m_f->change());
    QTest::qWait(kSettleMs);
    QVERIFY(m_f->change());
    QTest::qWait(kSettleMs);
    QCOMPARE(m_f->reloads, 0);

    m_f->setLocked(false);
    QTRY_COMPARE(m_f->reloads, 1);
    QTest::qWait(kSettleMs);
    QCOMPARE(m_f->reloads, 1);

    // The watch still works after the unlock.
    QVERIFY(m_f->change());
    QTRY_COMPARE(m_f->reloads, 2);
}

void TestConfigFileWatcher::lockDuringTheDelayPostponesTheReload()
{
    // The unlock with a changed file starts the delay at once, so the lock comes inside it.
    m_f->setLocked(true);
    QVERIFY(m_f->change());
    m_f->setLocked(false);
    m_f->setLocked(true);
    QTest::qWait(kSettleMs);
    QCOMPARE(m_f->reloads, 0);
    m_f->setLocked(false);
    QTRY_COMPARE(m_f->reloads, 1);
}

void TestConfigFileWatcher::failedLockStillReloads()
{
    // The lock client goes away before the compositor confirms the lock. No call reports the end of that lock.
    m_f->lock = ConfigWatchLock::Locking;
    QVERIFY(m_f->change());
    QTest::qWait(kSettleMs);
    QCOMPARE(m_f->reloads, 0);
    m_f->lock = ConfigWatchLock::Unlocked;
    QTRY_COMPARE(m_f->reloads, 1);
    QTest::qWait(kSettleMs);
    QCOMPARE(m_f->reloads, 1);
}

void TestConfigFileWatcher::unlockWithoutChangeDoesNotReload()
{
    m_f->setLocked(true);
    m_f->setLocked(false);
    QTest::qWait(kSettleMs);
    QCOMPARE(m_f->reloads, 0);
}

void TestConfigFileWatcher::loadWhileLockedCountsAsLoaded()
{
    m_f->setLocked(true);
    QVERIFY(m_f->change());
    m_f->load();
    m_f->setLocked(false);
    QTest::qWait(kSettleMs);
    QCOMPARE(m_f->reloads, 0);
}

void TestConfigFileWatcher::disabledWatchDoesNotReloadAfterUnlock()
{
    m_f->enabled = false;
    m_f->setLocked(true);
    QVERIFY(m_f->change());
    m_f->setLocked(false);
    QTest::qWait(kSettleMs);
    QCOMPARE(m_f->reloads, 0);
}

void TestConfigFileWatcher::aFileThatTurnsTheWatchOnReloads()
{
    m_f->enabled = false;
    QVERIFY(m_f->change());
    QTest::qWait(kSettleMs);
    QCOMPARE(m_f->reloads, 0);
    m_f->turnsOn = true;
    QVERIFY(m_f->change());
    QTRY_COMPARE(m_f->reloads, 1);
    // Not while the session is locked.
    m_f->setLocked(true);
    QVERIFY(m_f->change());
    QTest::qWait(kSettleMs);
    QCOMPARE(m_f->reloads, 1);
    m_f->setLocked(false);
    QTRY_COMPARE(m_f->reloads, 2);
    QCOMPARE(m_f->reloadsWhileLocked, 0);
}

void TestConfigFileWatcher::stopEndsTheReloads()
{
    m_f->setLocked(true);
    QVERIFY(m_f->change());
    m_f->setLocked(false);
    m_f->watcher->stop();
    QVERIFY(m_f->change());
    m_f->setLocked(false);
    QTest::qWait(kSettleMs);
    QCOMPARE(m_f->reloads, 0);
}

void TestConfigFileWatcher::writeDuringALoadReloadsOnceMore()
{
    bool written = false;
    m_f->duringLoad = [this, &written]() {
        written = m_f->change();
    };
    QVERIFY(m_f->change());
    QTRY_COMPARE(m_f->reloads, 2);
    QVERIFY(written);
    // The second load read the last version, so no loop follows.
    QTest::qWait(kSettleMs);
    QCOMPARE(m_f->reloads, 2);
}

void TestConfigFileWatcher::writeDuringALoadWhileLockedReloadsAfterUnlock()
{
    m_f->setLocked(true);
    bool written = false;
    m_f->duringLoad = [this, &written]() {
        written = m_f->change();
    };
    m_f->load();
    QVERIFY(written);
    QTest::qWait(kSettleMs);
    QCOMPARE(m_f->reloads, 0);
    m_f->setLocked(false);
    QTRY_COMPARE(m_f->reloads, 1);
    QTest::qWait(kSettleMs);
    QCOMPARE(m_f->reloads, 1);
}

void TestConfigFileWatcher::writeBeforeTheWatcherStartsReloadsOnce()
{
    // init() wrote the file after the first load and before it made the watcher.
    QTRY_COMPARE(m_f->reloads, 1);
    QTest::qWait(kSettleMs);
    QCOMPARE(m_f->reloads, 1);
}

void TestConfigFileWatcher::writeBeforeALoadDoesNotReload()
{
    // A settings page or an IPC call saves the file and then loads it.
    QVERIFY(m_f->change());
    m_f->load();
    QTest::qWait(kSettleMs);
    QCOMPARE(m_f->reloads, 0);
}

QTEST_GUILESS_MAIN(TestConfigFileWatcher)

#include "test_config_file_watcher.moc"
