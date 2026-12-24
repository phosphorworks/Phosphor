// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

// ConfigFileWatcher: when it reloads the config file, with the session unlocked, locked and between the two.

#include <config/ConfigFileWatcher.h>

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QIODevice>
#include <QString>
#include <QTemporaryDir>
#include <QTest>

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
    ConfigWatchLock lock = ConfigWatchLock::Unlocked;
    int reloads = 0;
    int reloadsWhileLocked = 0;
    std::unique_ptr<ConfigFileWatcher> watcher;

    void startWatcher()
    {
        ConfigFileWatcherHooks hooks;
        hooks.enabled = [this]() {
            return enabled;
        };
        hooks.lock = [this]() {
            return lock;
        };
        hooks.reload = [this]() {
            ++reloads;
            reloadsWhileLocked += lock == ConfigWatchLock::Unlocked ? 0 : 1;
            watcher->markLoaded();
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
    void changeWhileLockedReloadsOnceAfterUnlock();
    void lockDuringTheDelayPostponesTheReload();
    void failedLockStillReloads();
    void unlockWithoutChangeDoesNotReload();
    void loadWhileLockedCountsAsLoaded();
    void disabledWatchDoesNotReloadAfterUnlock();
    void stopEndsTheReloads();

private:
    std::unique_ptr<Fixture> m_f;
};

void TestConfigFileWatcher::init()
{
    m_f = std::make_unique<Fixture>();
    QVERIFY(m_f->dir.isValid());
    if (qstrcmp(QTest::currentTestFunction(), "reloadsWhenTheDirectoryAppears") != 0) {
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
    m_f->watcher->markLoaded();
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

QTEST_GUILESS_MAIN(TestConfigFileWatcher)

#include "test_config_file_watcher.moc"
