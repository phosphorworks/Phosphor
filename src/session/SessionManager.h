// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <session/IdleHolds.h>

#include <QDBusContext>
#include <QList>
#include <QMap>
#include <QObject>
#include <QPointer>
#include <QProcessEnvironment>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVariantMap>

#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <unordered_map>
#include <vector>

class QDBusServiceWatcher;
class QProcess;

namespace Phosphor {

class Compositor;

/// Parsed XDG autostart desktop entry ready to launch.
struct AutostartEntry
{
    QString id; ///< Desktop file basename (e.g. "foo.desktop").
    QString filePath;
    QString name;
    QStringList execArgs;
    QString workingDirectory;
};

/// Configuration options for SessionManager.
/// Side-effecting host integrations default to false so headless and nested tests
/// never mutate the host desktop session, systemd user unit state, or logind.
struct SessionManagerOptions
{
    QString waylandDisplay;
    QString ipcSocketPath;
    /// The role socket of the placement engine. Empty when another process holds it.
    QString placementSocketPath;
    QString x11Display;
    QString xauthorityPath;
    QStringList lockCommand{QStringLiteral("lambentctl"), QStringLiteral("call"), QStringLiteral("lock.lock")};
    bool lockBeforeSleep = true;
    std::int32_t idleLockTimeoutSec = 300;
    std::int32_t idleDpmsTimeoutSec = 600;
    int sleepLockTimeoutMs = 2000;
    QString cursorTheme;
    int cursorSize = 24;

    bool exportEnvironment = false;
    bool enableAutostart = false;
    bool enableStartupCommands = false;
    bool connectLogind = false;
    bool enableScreenSaverBridge = false;
    bool enableLocking = true;

    QString currentDesktop = QStringLiteral("Phosphor");
    QStringList autostartSearchDirs;
    QString logindService = QStringLiteral("org.freedesktop.login1");
    QString logindObjectPath = QStringLiteral("/org/freedesktop/login1");

    /// Optional overrides for unit testing without touching host processes or D-Bus.
    std::function<bool(const QStringList& args, const QProcessEnvironment& env, const QString& workDir)>
        processLauncher;
    std::function<void()> quitCallback;
    std::function<int()> sleepInhibitorAcquirer;
    std::function<bool()> lockedHintReader;
    /// The wait before the first new start of the lock command after its client died. Each later wait is twice as long.
    std::chrono::milliseconds lockRestartDelay{1000};
};

class SessionManager;

/**
 * @brief D-Bus adaptor object exposing the standard org.freedesktop.ScreenSaver interface.
 */
class ScreenSaverBridgeObject final : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.ScreenSaver")

public:
    explicit ScreenSaverBridgeObject(SessionManager* owner, QObject* parent = nullptr);
    ~ScreenSaverBridgeObject() override = default;

public Q_SLOTS:
    Q_SCRIPTABLE quint32 Inhibit(const QString& applicationName, const QString& reasonForInhibit);
    Q_SCRIPTABLE void UnInhibit(quint32 cookie);
    Q_SCRIPTABLE quint32 Throttle(const QString& applicationName, const QString& reasonForInhibit);
    Q_SCRIPTABLE void UnThrottle(quint32 cookie);
    Q_SCRIPTABLE void Lock();
    Q_SCRIPTABLE void SimulateUserActivity();
    Q_SCRIPTABLE bool GetActive();
    Q_SCRIPTABLE quint32 GetActiveTime();
    Q_SCRIPTABLE quint32 GetSessionIdleTime();
    Q_SCRIPTABLE bool SetActive(bool active);

Q_SIGNALS:
    Q_SCRIPTABLE void ActiveChanged(bool newState);

private:
    QPointer<SessionManager> m_owner;
};

/**
 * @brief Manages Phosphor's desktop session lifecycle (workspace#6 Phase 11).
 *
 * Handles systemd/D-Bus activation environment export, XDG autostart discovery
 * and launching, logind PrepareForSleep delay inhibitor, the logind LockedHint,
 * the lock at startup when LockedHint is set, org.freedesktop.ScreenSaver D-Bus idle-inhibit forwarding into
 * ExtIdleGlobal, and clean logout.
 */
class SessionManager final : public QObject
{
    Q_OBJECT

public:
    SessionManager(Compositor* compositor, SessionManagerOptions options = {}, QObject* parent = nullptr);
    ~SessionManager() override;

    SessionManager(const SessionManager&) = delete;
    SessionManager& operator=(const SessionManager&) = delete;

    bool start();
    void stop();

    [[nodiscard]] bool isRunning() const noexcept
    {
        return m_running;
    }

    void setLockCommand(const QStringList& command);
    [[nodiscard]] QStringList lockCommand() const
    {
        return m_options.lockCommand;
    }

    void setLockBeforeSleep(bool enabled) noexcept;
    [[nodiscard]] bool lockBeforeSleep() const noexcept
    {
        return m_options.lockBeforeSleep;
    }

    void setIdleLockTimeoutSec(std::int32_t seconds);
    [[nodiscard]] std::int32_t idleLockTimeoutSec() const noexcept
    {
        return m_options.idleLockTimeoutSec;
    }

    void setIdleDpmsTimeoutSec(std::int32_t seconds);
    [[nodiscard]] std::int32_t idleDpmsTimeoutSec() const noexcept
    {
        return m_options.idleDpmsTimeoutSec;
    }

    /// Update X11 DISPLAY and XAUTHORITY once rootless XWayland starts or stops.
    void updateX11Environment(const QString& display, const QString& xauthority);

    /// Update XCURSOR_THEME and XCURSOR_SIZE for child processes and activation environment.
    void setCursorEnvironment(const QString& theme, int size);
    /// Re-export PHOSPHOR_* appearance variables to the activation environment when running.
    void syncAppearanceEnvironment();
    [[nodiscard]] QString cursorTheme() const
    {
        return m_options.cursorTheme;
    }
    [[nodiscard]] int cursorSize() const noexcept
    {
        return m_options.cursorSize;
    }

    /// Update custom user environment variables exported to child processes and session activation.
    void setExtraEnvironment(const QMap<QString, QString>& env);
    [[nodiscard]] QMap<QString, QString> extraEnvironment() const
    {
        return m_extraEnvironment;
    }

    /// Update startup (execOnce) and reload (execOnReload) command lists.
    void setStartupCommands(const QList<QStringList>& execOnce, const QList<QStringList>& execOnReload);
    void setXdgAutostartEnabled(bool enabled) noexcept;
    [[nodiscard]] bool xdgAutostartEnabled() const noexcept
    {
        return m_xdgAutostartPreference;
    }

    /// The wait after the unlock for the commands of a reload that ran while the session was locked. It is longer than
    /// ConfigFileWatcher::ReloadDelay. When the unlock also reloads a changed config file, that reload runs the
    /// commands, and they do not run twice.
    static constexpr std::chrono::milliseconds PendingReloadCommandsDelay{500};

    /// Launch configured execOnce commands (at most once per session) and execOnReload commands.
    void runStartupCommands();
    /// Launch configured execOnReload commands after a live configuration reload. While the session is locked, it
    /// waits, and the commands run once, PendingReloadCommandsDelay after the unlock.
    void runReloadCommands();

    /// Spawn the configured lock client. True without a spawn when a lock client holds the lock. When the session is
    /// locked and its lock client is gone, this starts a new one, which takes over the lock.
    bool requestLock();

    /// The starts of the lock command after a lock client died. The waits between them add up to about two minutes.
    static constexpr int MaxLockRestarts = 8;
    static constexpr int MaxLockRestartDelayFactor = 32;
    /// After a lock client held the lock for this many first waits, a crash gets all the starts again.
    static constexpr int LockClientSettleFactor = 60;

    /// The starts since the last lock client that worked.
    [[nodiscard]] int lockRestarts() const noexcept
    {
        return m_lockRestarts;
    }

    /// Request clean compositor shutdown.
    bool requestQuit();

    /// Set the role socket of the placement engine (SessionManagerOptions::placementSocketPath). Call it before
    /// start().
    void setPlacementSocketPath(const QString& path);

    /// Build the child process environment with WAYLAND_DISPLAY, PHOSPHOR_SOCKET, PHOSPHOR_PLACEMENT_SOCKET,
    /// XDG_CURRENT_DESKTOP, XDG_SESSION_TYPE, default QT_QPA_PLATFORMTHEME=xdgdesktopportal
    /// (preserving any user-supplied value), and optional DISPLAY/XAUTHORITY.
    [[nodiscard]] QProcessEnvironment childProcessEnvironment() const;

    /// Check startup logind LockedHint and trigger requestLock() when true.
    void checkStartupLockedHint();

    /// Handle a logind PrepareForSleep(goingToSleep) transition.
    void handlePrepareForSleep(bool goingToSleep);

    /// Handle a Compositor ext_session_lock_v1 lock/unlock state transition.
    void handleSessionLockedChanged(bool locked);

    static constexpr std::size_t MaxScreenSaverInhibitsTotal = 256;
    static constexpr std::size_t MaxScreenSaverInhibitsPerOwner = 32;
    static constexpr std::size_t MaxScreenSaverThrottlesTotal = 256;
    static constexpr std::size_t MaxScreenSaverThrottlesPerOwner = 32;
    static constexpr qsizetype MaxScreenSaverStringLength = 256;

    /// ScreenSaver inhibit and throttle table operations (called by D-Bus bridge and tests).
    /// Returns 0 if limits are exceeded or caller already vanished.
    quint32 inhibitScreenSaver(const QString& ownerService, const QString& applicationName, const QString& reason);
    bool uninhibitScreenSaver(quint32 cookie, const QString& callerService = {});
    void removeScreenSaverInhibitsForOwner(const QString& ownerService);

    quint32 throttleScreenSaver(const QString& ownerService, const QString& applicationName, const QString& reason);
    bool unthrottleScreenSaver(quint32 cookie, const QString& callerService = {});
    void removeScreenSaverThrottlesForOwner(const QString& ownerService);

    /// Whether the session is idle, and what stops the idle time.
    struct IdleState
    {
        bool idle = false; ///< The time before the lock or before the outputs turn off ended, with no input since.
        bool inhibited = false;
        std::uint32_t inhibitorCount = 0;

        bool operator==(const IdleState&) const = default;
    };
    [[nodiscard]] IdleState idleState() const;
    /// Each hold, ScreenSaver inhibit and Wayland inhibitor that stops the idle time now.
    [[nodiscard]] std::vector<IdleInhibitor> idleInhibitors() const;

    /// Stop the idle time. Gives the ID for releaseIdle(), or the reason why there is no hold.
    [[nodiscard]] std::expected<QString, QString> inhibitIdle(const IdleHolds::Request& request);
    /// False when inhibitIdle() gave no such ID, or its hold ended.
    bool releaseIdle(const QString& id);
    void releaseIdleHoldsOf(quint64 connection);

    /// Leave the idle times to the program @p app until @p connection closes: this class then neither locks the session
    /// nor turns the outputs off after a time. With more than one claim, the times stay off until the last one ends.
    /// Gives the reason when there is no claim.
    [[nodiscard]] std::expected<void, QString> claimIdle(quint64 connection, const QString& app);
    /// The times of this class start again from now when the last claim ends.
    void releaseIdleClaimOf(quint64 connection);
    [[nodiscard]] bool isIdleClaimed() const noexcept;
    /// The program with the oldest claim. Empty when there is no claim.
    [[nodiscard]] QString idleClaimedBy() const;

    /// Simulate user activity (resets compositor idle timers and wakes idle DPMS without unlocking).
    void simulateUserActivity();

    /// ScreenSaver active/idle state queries and requests.
    [[nodiscard]] bool isScreenSaverActive() const noexcept;
    [[nodiscard]] quint32 screenSaverActiveTimeSec() const noexcept;
    [[nodiscard]] quint32 sessionIdleTimeSec() const noexcept;
    bool setScreenSaverActive(bool active);

    [[nodiscard]] bool isSleepInhibitorHeld() const noexcept
    {
        return m_sleepInhibitorFd >= 0;
    }
    [[nodiscard]] bool isWaitingForSleepLock() const noexcept
    {
        return m_waitingForSleepLock;
    }
    [[nodiscard]] std::uint32_t screenSaverInhibitCount() const noexcept
    {
        return static_cast<std::uint32_t>(m_screenSaverInhibits.size());
    }
    [[nodiscard]] std::uint32_t screenSaverThrottleCount() const noexcept
    {
        return static_cast<std::uint32_t>(m_screenSaverThrottles.size());
    }
    [[nodiscard]] bool isSessionLocked() const noexcept;
    [[nodiscard]] QVariantMap statusMap() const;

    /// Discover qualifying XDG autostart entries from @p searchDirs for @p currentDesktop.
    [[nodiscard]] static std::vector<AutostartEntry>
    discoverAutostartEntries(const QStringList& searchDirs, const QString& currentDesktop = QStringLiteral("Phosphor"));

    /// Parse a desktop entry Exec= line into argv tokens, stripping XDG field codes.
    [[nodiscard]] static QStringList parseDesktopExec(const QString& execLine, const QString& name = {},
                                                      const QString& icon = {}, const QString& filePath = {});

    /// Default XDG autostart directory list ($XDG_CONFIG_HOME/autostart + $XDG_CONFIG_DIRS/autostart).
    [[nodiscard]] static QStringList defaultAutostartSearchDirs();

Q_SIGNALS:
    void lockedChanged(bool locked);
    void screenSaverActiveChanged(bool active);
    void screenSaverInhibitCountChanged(quint32 count);
    void screenSaverThrottleCountChanged(quint32 count);
    /// idleState() changed.
    void idleStateChanged();
    /// The answer of idleClaimedBy(), or that there is a claim, changed.
    void idleClaimChanged();

private Q_SLOTS:
    void onDbusPrepareForSleep(bool goingToSleep);
    void onSleepLockTimeout();
    void onReloadCommandsDelayElapsed();
    void onLockRestartDelayElapsed();

private:
    struct ScreenSaverInhibitEntry
    {
        QString ownerService;
        QString applicationName;
        QString reason;
    };

    static void onCompositorSessionLockedChanged(void* userData, bool locked);
    static void onCompositorLockClientLost(void* userData);
    static void onIdleLockTriggered(void* userData);
    static void onIdleDpmsTriggered(void* userData);
    static void onIdleDpmsResumed(void* userData);
    static void onCompositorIdleChanged(void* userData);

    void syncIdleWatchers();
    void clearIdleWatchers();
    [[nodiscard]] bool isLockOrphaned() const noexcept;
    bool launchLockCommand();
    void startLockRestartTimer();
    void lockAtStartup();

    void exportActivationEnvironment(bool startTarget);
    // Also unsets `more`, the names of an unset that did not end.
    void unsetActivationEnvironment(const QStringList& more);
    void unsetActivationVariables(const QStringList& keys);
    void launchAutostartEntries();
    void setupLogind();
    void teardownLogind();
    void acquireSleepInhibitor();
    void releaseSleepInhibitor() noexcept;
    void queryLogindLockedHintAsync();
    void querySessionLockedHintProperty(const QString& sessionPath);
    /// Tell logind whether the session is locked. Waits for the read of the hint at the start, which needs the old
    /// value.
    void syncLockedHint();
    void setupScreenSaverBridge();
    void teardownScreenSaverBridge();
    void syncExternalIdleInhibit();
    void syncScreenSaverThrottleCount();
    void syncIdleState();
    void emitScreenSaverActiveChanged(bool active);
    [[nodiscard]] std::uint64_t currentMonotonicNs() const noexcept;
    [[nodiscard]] bool hasWatchedScreenSaverEntries(const QString& ownerService) const noexcept;
    bool launchDetachedProcess(const QStringList& args, const QProcessEnvironment& env, const QString& workDir = {});
    // The helpers run one at a time in the order of the calls, so the last request is the one that stays.
    void enqueueHelper(const QString& program, const QStringList& args, const QProcessEnvironment& env);
    void startNextHelper();
    // Stops the helper that runs and drops the others. Gives the names that they had still to unset.
    [[nodiscard]] QStringList cancelHelpers();

    struct HelperCall
    {
        QString program;
        QStringList args;
        QProcessEnvironment env;
    };

    Compositor* m_compositor = nullptr;
    SessionManagerOptions m_options;
    bool m_running = false;
    bool m_environmentExported = false;
    bool m_injectedQtPlatformTheme = false;
    QList<HelperCall> m_helperQueue;
    HelperCall m_helperCall; // What m_helperProcess runs.
    QProcess* m_helperProcess = nullptr; // The helper that runs. This object is its parent.
    QStringList m_exportedFontVariables; // The font names in the activation environment.
    bool m_logindConnected = false;
    QString m_logindSessionPath; // Empty until the read of LockedHint at the start ended.
    bool m_lockedHint = false; // The LockedHint that logind has.
    bool m_screenSaverRegistered = false;
    bool m_screenSaverAliasRegistered = false;
    bool m_waitingForSleepLock = false;
    int m_sleepInhibitorFd = -1;
    quint32 m_nextScreenSaverCookie = 1;
    quint32 m_nextScreenSaverThrottleCookie = 1;
    std::uint32_t m_lastEmittedInhibitCount = 0;
    std::uint32_t m_lastEmittedThrottleCount = 0;
    bool m_sessionLockedActive = false;
    std::uint64_t m_lockedSinceNs = 0;
    std::uint64_t m_sessionGeneration = 0;
    std::uint64_t m_sleepInhibitorGeneration = 0;
    std::uint64_t m_idleLockWatcherId = 0;
    std::uint64_t m_idleDpmsWatcherId = 0;
    std::int32_t m_syncedIdleLockSec = -1;
    std::int32_t m_syncedIdleDpmsSec = -1;
    bool m_dpmsOffByIdle = false;
    struct IdleClaim
    {
        quint64 connection = 0;
        QString app;
    };
    std::vector<IdleClaim> m_idleClaims; ///< The oldest first.
    bool m_xdgAutostartPreference = true;
    bool m_execOnceRan = false;
    bool m_reloadCommandsPending = false;
    bool m_reloadCommandsDelayBeganLocked = false;
    QMap<QString, QString> m_extraEnvironment;
    QList<QStringList> m_execOnceCommands;
    QList<QStringList> m_execOnReloadCommands;
    std::unordered_map<quint32, ScreenSaverInhibitEntry> m_screenSaverInhibits;
    std::unordered_map<quint32, ScreenSaverInhibitEntry> m_screenSaverThrottles;
    IdleHolds m_idleHolds;
    IdleState m_idleState; ///< What idleStateChanged() told last.

    QTimer m_sleepLockTimer;
    QTimer m_reloadCommandsTimer;
    QTimer m_lockRestartTimer;
    int m_lockRestarts = 0;
    bool m_lockClientSettles = false; // The timer waits to see that the new lock client lives.
    bool m_lockingAtStartup = false; // LockedHint was set at startup, and no lock client locked the session yet.
    std::unique_ptr<ScreenSaverBridgeObject> m_screenSaverBridge;
    std::unique_ptr<ScreenSaverBridgeObject> m_screenSaverAliasBridge;
    std::unique_ptr<QDBusServiceWatcher> m_screenSaverWatcher;
};

} // namespace Phosphor
