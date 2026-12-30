// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <session/SessionManager.h>

#include <config/ConfigKeys.h>
#include <core/Compositor.h>

#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusError>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusPendingCall>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusServiceWatcher>
#include <QDBusUnixFileDescriptor>
#include <QDBusVariant>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLoggingCategory>
#include <QProcess>
#include <QStandardPaths>
#include <QTextStream>

#include <csignal>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <limits>
#include <memory>
#include <unordered_set>
#include <utility>

namespace Phosphor {

Q_LOGGING_CATEGORY(lcPhosphorSession, "phosphor.session", QtInfoMsg)

namespace {

[[nodiscard]] bool desktopListContainsAny(const QString& semicolonList, const QStringList& desktops)
{
    const QStringList entries = semicolonList.split(QLatin1Char(';'), Qt::SkipEmptyParts);
    for (const QString& entry : entries) {
        const QString trimmed = entry.trimmed();
        if (desktops.contains(trimmed)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool tryExecAvailable(const QString& tryExec)
{
    const QString trimmed = tryExec.trimmed();
    if (trimmed.isEmpty()) {
        return true;
    }
    if (QDir::isAbsolutePath(trimmed)) {
        const QFileInfo fi(trimmed);
        return fi.exists() && fi.isFile() && fi.isExecutable();
    }
    return !QStandardPaths::findExecutable(trimmed).isEmpty();
}

} // namespace

ScreenSaverBridgeObject::ScreenSaverBridgeObject(SessionManager* owner, QObject* parent)
    : QObject(parent)
    , m_owner(owner)
{
}

quint32 ScreenSaverBridgeObject::Inhibit(const QString& applicationName, const QString& reasonForInhibit)
{
    if (!m_owner) {
        if (calledFromDBus()) {
            sendErrorReply(QDBusError::Failed, QStringLiteral("Session manager is unavailable"));
        }
        return 0;
    }
    const QPointer<ScreenSaverBridgeObject> self(this);
    const QString caller = calledFromDBus() ? message().service() : QString{};
    const quint32 cookie = m_owner->inhibitScreenSaver(caller, applicationName, reasonForInhibit);
    if (cookie == 0 && self && calledFromDBus()) {
        sendErrorReply(QDBusError::LimitsExceeded, QStringLiteral("Maximum active ScreenSaver inhibits reached"));
    }
    return cookie;
}

void ScreenSaverBridgeObject::UnInhibit(quint32 cookie)
{
    if (!m_owner) {
        if (calledFromDBus()) {
            sendErrorReply(QDBusError::Failed, QStringLiteral("Session manager is unavailable"));
        }
        return;
    }
    const QString caller = calledFromDBus() ? message().service() : QString{};
    (void)m_owner->uninhibitScreenSaver(cookie, caller);
}

quint32 ScreenSaverBridgeObject::Throttle(const QString& applicationName, const QString& reasonForInhibit)
{
    if (!m_owner) {
        if (calledFromDBus()) {
            sendErrorReply(QDBusError::Failed, QStringLiteral("Session manager is unavailable"));
        }
        return 0;
    }
    const QPointer<ScreenSaverBridgeObject> self(this);
    const QString caller = calledFromDBus() ? message().service() : QString{};
    const quint32 cookie = m_owner->throttleScreenSaver(caller, applicationName, reasonForInhibit);
    if (cookie == 0 && self && calledFromDBus()) {
        sendErrorReply(QDBusError::LimitsExceeded, QStringLiteral("Maximum active ScreenSaver throttles reached"));
    }
    return cookie;
}

void ScreenSaverBridgeObject::UnThrottle(quint32 cookie)
{
    if (!m_owner) {
        if (calledFromDBus()) {
            sendErrorReply(QDBusError::Failed, QStringLiteral("Session manager is unavailable"));
        }
        return;
    }
    const QString caller = calledFromDBus() ? message().service() : QString{};
    (void)m_owner->unthrottleScreenSaver(cookie, caller);
}

void ScreenSaverBridgeObject::Lock()
{
    if (!m_owner) {
        if (calledFromDBus()) {
            sendErrorReply(QDBusError::Failed, QStringLiteral("Session manager is unavailable"));
        }
        return;
    }
    const QPointer<ScreenSaverBridgeObject> self(this);
    if (!m_owner->requestLock() && self && calledFromDBus()) {
        sendErrorReply(QDBusError::Failed, QStringLiteral("Failed to lock session"));
    }
}

void ScreenSaverBridgeObject::SimulateUserActivity()
{
    if (!m_owner) {
        if (calledFromDBus()) {
            sendErrorReply(QDBusError::Failed, QStringLiteral("Session manager is unavailable"));
        }
        return;
    }
    m_owner->simulateUserActivity();
}

bool ScreenSaverBridgeObject::GetActive()
{
    if (!m_owner) {
        if (calledFromDBus()) {
            sendErrorReply(QDBusError::Failed, QStringLiteral("Session manager is unavailable"));
        }
        return false;
    }
    return m_owner->isScreenSaverActive();
}

quint32 ScreenSaverBridgeObject::GetActiveTime()
{
    if (!m_owner) {
        if (calledFromDBus()) {
            sendErrorReply(QDBusError::Failed, QStringLiteral("Session manager is unavailable"));
        }
        return 0;
    }
    return m_owner->screenSaverActiveTimeSec();
}

quint32 ScreenSaverBridgeObject::GetSessionIdleTime()
{
    if (!m_owner) {
        if (calledFromDBus()) {
            sendErrorReply(QDBusError::Failed, QStringLiteral("Session manager is unavailable"));
        }
        return 0;
    }
    return m_owner->sessionIdleTimeSec();
}

bool ScreenSaverBridgeObject::SetActive(bool active)
{
    if (!m_owner) {
        if (calledFromDBus()) {
            sendErrorReply(QDBusError::Failed, QStringLiteral("Session manager is unavailable"));
        }
        return false;
    }
    return m_owner->setScreenSaverActive(active);
}

namespace {

// The variables that name a font. They exist only while the user selects a font.
QStringList fontVariables()
{
    return {QStringLiteral("PHOSPHOR_FIXED_FONT")};
}

} // namespace

SessionManager::SessionManager(Compositor* compositor, SessionManagerOptions options, QObject* parent)
    : QObject(parent)
    , m_compositor(compositor)
    , m_options(std::move(options))
{
    m_options.idleLockTimeoutSec = std::clamp<std::int32_t>(m_options.idleLockTimeoutSec, 0, 86400);
    m_options.idleDpmsTimeoutSec = std::clamp<std::int32_t>(m_options.idleDpmsTimeoutSec, 0, 86400);
    m_options.cursorTheme = m_options.cursorTheme.trimmed();
    m_options.cursorSize = std::clamp(m_options.cursorSize, 16, 96);
    if (!m_options.enableLocking) {
        m_options.lockCommand.clear();
    }
    m_sleepLockTimer.setSingleShot(true);
    QObject::connect(&m_sleepLockTimer, &QTimer::timeout, this, &SessionManager::onSleepLockTimeout);
    m_reloadCommandsTimer.setSingleShot(true);
    m_reloadCommandsTimer.setInterval(PendingReloadCommandsDelay);
    QObject::connect(&m_reloadCommandsTimer, &QTimer::timeout, this, &SessionManager::onReloadCommandsDelayElapsed);
    m_lockRestartTimer.setSingleShot(true);
    QObject::connect(&m_lockRestartTimer, &QTimer::timeout, this, &SessionManager::onLockRestartDelayElapsed);
    QObject::connect(&m_idleHolds, &IdleHolds::changed, this, &SessionManager::syncExternalIdleInhibit);
}

SessionManager::~SessionManager()
{
    stop();
}

void SessionManager::onCompositorSessionLockedChanged(void* userData, bool locked)
{
    if (auto* self = static_cast<SessionManager*>(userData)) {
        self->handleSessionLockedChanged(locked);
    }
}

void SessionManager::onCompositorLockClientLost(void* userData)
{
    auto* const self = static_cast<SessionManager*>(userData);
    if (!self || !self->m_running || !self->m_options.enableLocking) {
        return;
    }
    qCWarning(lcPhosphorSession) << "The lock client is gone. The session stays locked.";
    self->startLockRestartTimer();
}

bool SessionManager::isLockOrphaned() const noexcept
{
    return isSessionLocked() && m_compositor->sessionLock().isOrphaned();
}

void SessionManager::startLockRestartTimer()
{
    m_lockClientSettles = false;
    const int factor = std::min(1 << std::min(m_lockRestarts, 30), MaxLockRestartDelayFactor);
    m_lockRestartTimer.start(m_options.lockRestartDelay * factor);
}

void SessionManager::lockAtStartup()
{
    qCInfo(lcPhosphorSession) << "logind LockedHint is active at startup; launching lock client";
    // The desktop shell that the lock command calls can still be starting.
    m_lockingAtStartup = true;
    (void)launchLockCommand();
    startLockRestartTimer();
}

void SessionManager::onLockRestartDelayElapsed()
{
    if (!m_running) {
        return;
    }
    const bool openAtStartup = m_lockingAtStartup && !isSessionLocked();
    if (!isLockOrphaned() && !openAtStartup) {
        // A lock client has the lock. When it still has it after this wait, it works, and a later crash gets all the
        // starts again.
        if (m_lockClientSettles) {
            m_lockRestarts = 0;
        } else if (isSessionLocked()) {
            m_lockClientSettles = true;
            m_lockRestartTimer.start(m_options.lockRestartDelay * LockClientSettleFactor);
        }
        return;
    }
    if (m_lockRestarts >= MaxLockRestarts && openAtStartup) {
        qCCritical(lcPhosphorSession) << "No lock client locked the session at startup. The session is open:"
                                      << m_options.lockCommand;
        m_lockingAtStartup = false;
        m_lockRestarts = 0;
        syncLockedHint();
        return;
    }
    if (m_lockRestarts >= MaxLockRestarts) {
        qCCritical(lcPhosphorSession)
            << "No lock client took over the lock. The session stays locked. Call session.lock"
            << "to start the lock command again:" << m_options.lockCommand;
        // The user can start a lock client by hand. When that one dies, the starts begin again.
        m_lockRestarts = 0;
        return;
    }
    ++m_lockRestarts;
    (void)launchLockCommand();
    startLockRestartTimer();
}

bool SessionManager::start()
{
    if (m_running) {
        return true;
    }
    m_running = true;
    ++m_sessionGeneration;

    if (m_compositor) {
        m_compositor->setSessionObserver(
            SessionObserver{this, &SessionManager::onCompositorSessionLockedChanged,
                            m_options.enableLocking ? &SessionManager::onCompositorLockClientLost : nullptr});
        m_compositor->idle().setObserver(this, &SessionManager::onCompositorIdleChanged);
        syncIdleWatchers();
    }
    m_sessionLockedActive = isSessionLocked();
    m_lockedSinceNs = m_sessionLockedActive ? currentMonotonicNs() : 0ULL;
    if (m_options.enableLocking && isLockOrphaned()) {
        startLockRestartTimer();
    }

    if (m_options.exportEnvironment) {
        // A session that crashed left its names in the user manager.
        m_exportedFontVariables = fontVariables();
        exportActivationEnvironment(/*startTarget=*/true);
    }

    if (m_options.enableScreenSaverBridge) {
        setupScreenSaverBridge();
    }

    if (m_options.connectLogind) {
        setupLogind();
    } else if (m_options.sleepInhibitorAcquirer) {
        acquireSleepInhibitor();
    }

    checkStartupLockedHint();

    if (m_options.enableAutostart && m_xdgAutostartPreference) {
        launchAutostartEntries();
    }

    return true;
}

void SessionManager::stop()
{
    ++m_sessionGeneration;
    m_waitingForSleepLock = false;
    m_sleepLockTimer.stop();

    if (m_running) {
        m_running = false;
        m_execOnceRan = false;
        m_reloadCommandsPending = false;
        m_reloadCommandsDelayBeganLocked = false;
        m_reloadCommandsTimer.stop();
        m_lockRestartTimer.stop();
        m_lockRestarts = 0;
        m_lockingAtStartup = false;
        m_logindSessionPath.clear();
        teardownLogind();
        teardownScreenSaverBridge();

        // An export that still waits or runs must not set a variable again after the unset.
        const QStringList notUnset = cancelHelpers();
        if (m_environmentExported) {
            unsetActivationEnvironment(notUnset);
            m_environmentExported = false;
        }

        if (m_compositor) {
            clearIdleWatchers();
            m_compositor->setSessionObserver(SessionObserver{});
            m_compositor->idle().setObserver(nullptr, nullptr);
        }
    }

    releaseSleepInhibitor();
    m_sessionLockedActive = false;
    m_lockedSinceNs = 0ULL;
    m_screenSaverInhibits.clear();
    m_screenSaverThrottles.clear();
    m_idleHolds.clear();
    if (!m_idleClaims.empty()) {
        m_idleClaims.clear();
        Q_EMIT idleClaimChanged();
    }
    syncExternalIdleInhibit();
    syncScreenSaverThrottleCount();
}

void SessionManager::setLockCommand(const QStringList& command)
{
    if (!m_options.enableLocking) {
        return;
    }
    if (!command.isEmpty() && !command.first().isEmpty()) {
        m_options.lockCommand = command;
    }
}

void SessionManager::setLockBeforeSleep(bool enabled) noexcept
{
    m_options.lockBeforeSleep = enabled;
}

void SessionManager::setIdleLockTimeoutSec(std::int32_t seconds)
{
    const std::int32_t clamped = std::clamp<std::int32_t>(seconds, 0, 86400);
    if (m_options.idleLockTimeoutSec == clamped) {
        return;
    }
    m_options.idleLockTimeoutSec = clamped;
    if (m_running) {
        syncIdleWatchers();
    }
}

void SessionManager::setIdleDpmsTimeoutSec(std::int32_t seconds)
{
    const std::int32_t clamped = std::clamp<std::int32_t>(seconds, 0, 86400);
    if (m_options.idleDpmsTimeoutSec == clamped) {
        return;
    }
    m_options.idleDpmsTimeoutSec = clamped;
    if (m_running) {
        syncIdleWatchers();
    }
}

void SessionManager::onIdleLockTriggered(void* userData)
{
    auto* self = static_cast<SessionManager*>(userData);
    if (!self || !self->m_running) {
        return;
    }
    (void)self->requestLock();
}

void SessionManager::onIdleDpmsTriggered(void* userData)
{
    auto* self = static_cast<SessionManager*>(userData);
    if (!self || !self->m_running || !self->m_compositor) {
        return;
    }
    self->m_dpmsOffByIdle = true;
    self->m_compositor->turnOutputsOffByIdle();
}

void SessionManager::onIdleDpmsResumed(void* userData)
{
    auto* self = static_cast<SessionManager*>(userData);
    if (!self || !self->m_running || !self->m_compositor || !self->m_dpmsOffByIdle) {
        return;
    }
    self->m_dpmsOffByIdle = false;
    self->m_compositor->turnOutputsOnAfterIdle();
    if (!self->m_idleClaims.empty()) {
        self->syncIdleWatchers(); // The watcher stayed only for this.
    }
}

void SessionManager::syncIdleWatchers()
{
    if (!m_compositor) {
        return;
    }
    auto syncOne = [&](std::uint64_t& watcherId, std::int32_t& syncedSec, std::int32_t timeoutSec,
                       void (*onIdled)(void*), void (*onResumed)(void*)) {
        if (syncedSec == timeoutSec && (timeoutSec <= 0 || watcherId != 0)) {
            return;
        }
        syncedSec = timeoutSec;
        if (timeoutSec <= 0) {
            if (watcherId != 0) {
                m_compositor->idle().removeInternalWatcher(watcherId);
                watcherId = 0;
            }
            return;
        }
        const auto timeoutMs = static_cast<std::uint32_t>(timeoutSec) * 1000u;
        if (watcherId == 0) {
            watcherId = m_compositor->idle().addInternalWatcher(timeoutMs, /*respectInhibitors=*/true, this, onIdled,
                                                                onResumed);
        } else {
            m_compositor->idle().updateInternalWatcherTimeout(watcherId, timeoutMs);
        }
    };

    const bool claimed = !m_idleClaims.empty();
    syncOne(m_idleLockWatcherId, m_syncedIdleLockSec, claimed ? 0 : m_options.idleLockTimeoutSec,
            &SessionManager::onIdleLockTriggered, nullptr);
    // Outputs that are dark by the idle time stay dark at a claim. Their watcher stays until the next activity turns
    // them on.
    syncOne(m_idleDpmsWatcherId, m_syncedIdleDpmsSec, claimed && !m_dpmsOffByIdle ? 0 : m_options.idleDpmsTimeoutSec,
            &SessionManager::onIdleDpmsTriggered, &SessionManager::onIdleDpmsResumed);
    if (m_options.idleDpmsTimeoutSec <= 0 && m_dpmsOffByIdle) {
        m_dpmsOffByIdle = false;
        m_compositor->turnOutputsOnAfterIdle();
    }
    // A watcher that went away can have been idle.
    syncIdleState();
}

void SessionManager::clearIdleWatchers()
{
    m_syncedIdleLockSec = -1;
    m_syncedIdleDpmsSec = -1;
    if (!m_compositor) {
        m_idleLockWatcherId = 0;
        m_idleDpmsWatcherId = 0;
        m_dpmsOffByIdle = false;
        return;
    }
    if (m_idleLockWatcherId != 0) {
        m_compositor->idle().removeInternalWatcher(m_idleLockWatcherId);
        m_idleLockWatcherId = 0;
    }
    if (m_idleDpmsWatcherId != 0) {
        m_compositor->idle().removeInternalWatcher(m_idleDpmsWatcherId);
        m_idleDpmsWatcherId = 0;
    }
    m_dpmsOffByIdle = false;
}

void SessionManager::updateX11Environment(const QString& display, const QString& xauthority)
{
    m_options.x11Display = display;
    m_options.xauthorityPath = xauthority;
    if (m_running && m_options.exportEnvironment) {
        if (!display.isEmpty()) {
            exportActivationEnvironment(/*startTarget=*/false);
        } else {
            unsetActivationVariables({QStringLiteral("DISPLAY"), QStringLiteral("XAUTHORITY")});
        }
    }
}

void SessionManager::setCursorEnvironment(const QString& theme, int size)
{
    const QString trimmed = theme.trimmed();
    const int clampedSize = std::clamp(size, 16, 96);
    if (m_options.cursorTheme == trimmed && m_options.cursorSize == clampedSize) {
        return;
    }
    const bool clearingTheme = !m_options.cursorTheme.isEmpty() && trimmed.isEmpty();
    m_options.cursorTheme = trimmed;
    m_options.cursorSize = clampedSize;
    if (m_running && m_options.exportEnvironment) {
        if (clearingTheme) {
            unsetActivationVariables({QStringLiteral("XCURSOR_THEME")});
        }
        exportActivationEnvironment(/*startTarget=*/false);
    }
}

void SessionManager::syncAppearanceEnvironment()
{
    if (m_running && m_options.exportEnvironment) {
        exportActivationEnvironment(/*startTarget=*/false);
    }
}

void SessionManager::setExtraEnvironment(const QMap<QString, QString>& env)
{
    QMap<QString, QString> sanitized;
    for (auto it = env.cbegin(); it != env.cend(); ++it) {
        const QString key = it.key().trimmed();
        if (isValidEnvironmentName(key) && !it.value().contains(QChar(u'\0'))) {
            sanitized.insert(key, it.value());
        }
    }
    if (m_extraEnvironment == sanitized) {
        return;
    }
    QStringList removed;
    for (auto it = m_extraEnvironment.cbegin(); it != m_extraEnvironment.cend(); ++it) {
        if (!sanitized.contains(it.key())) {
            removed.append(it.key());
        }
    }
    m_extraEnvironment = std::move(sanitized);
    if (m_running && m_options.exportEnvironment) {
        for (const QString& key : std::as_const(removed)) {
            m_exportedFontVariables.removeAll(key);
        }
        unsetActivationVariables(removed);
        exportActivationEnvironment(/*startTarget=*/false);
    }
}

void SessionManager::setStartupCommands(const QList<QStringList>& execOnce, const QList<QStringList>& execOnReload)
{
    m_execOnceCommands.clear();
    for (const QStringList& cmd : execOnce) {
        if (!cmd.isEmpty() && !cmd.first().isEmpty()) {
            m_execOnceCommands.append(cmd);
        }
    }
    m_execOnReloadCommands.clear();
    for (const QStringList& cmd : execOnReload) {
        if (!cmd.isEmpty() && !cmd.first().isEmpty()) {
            m_execOnReloadCommands.append(cmd);
        }
    }
}

void SessionManager::setXdgAutostartEnabled(bool enabled) noexcept
{
    m_xdgAutostartPreference = enabled;
}

void SessionManager::runStartupCommands()
{
    if (!m_running || !m_options.enableStartupCommands || isSessionLocked()) {
        return;
    }
    const QProcessEnvironment env = childProcessEnvironment();
    if (!m_execOnceRan) {
        m_execOnceRan = true;
        for (const QStringList& cmd : m_execOnceCommands) {
            if (!launchDetachedProcess(cmd, env)) {
                qCWarning(lcPhosphorSession) << "Failed to launch startup execOnce command:" << cmd;
            }
        }
    }
    runReloadCommands();
}

void SessionManager::onReloadCommandsDelayElapsed()
{
    if (!m_reloadCommandsPending) {
        return;
    }
    if (!isSessionLocked() && std::exchange(m_reloadCommandsDelayBeganLocked, false)) {
        // The lock ended without a call of handleSessionLockedChanged(). Wait the full delay from now.
        m_reloadCommandsTimer.start();
        return;
    }
    runReloadCommands();
}

void SessionManager::runReloadCommands()
{
    if (!m_running || !m_options.enableStartupCommands) {
        return;
    }
    if (isSessionLocked()) {
        m_reloadCommandsPending = true;
        if (m_compositor->sessionLock().hasPendingLockedOutputs()) {
            // A lock that fails before its confirmation ends without a call of handleSessionLockedChanged(), so look
            // again.
            m_reloadCommandsDelayBeganLocked = true;
            m_reloadCommandsTimer.start();
        }
        return;
    }
    m_reloadCommandsPending = false;
    m_reloadCommandsDelayBeganLocked = false;
    m_reloadCommandsTimer.stop();
    const QProcessEnvironment env = childProcessEnvironment();
    for (const QStringList& cmd : m_execOnReloadCommands) {
        if (!launchDetachedProcess(cmd, env)) {
            qCWarning(lcPhosphorSession) << "Failed to launch startup execOnReload command:" << cmd;
        }
    }
}

bool SessionManager::isSessionLocked() const noexcept
{
    return m_compositor && m_compositor->isSessionLocked();
}

void SessionManager::setPlacementSocketPath(const QString& path)
{
    m_options.placementSocketPath = path;
}

QProcessEnvironment SessionManager::childProcessEnvironment() const
{
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    if (env.value(QStringLiteral("QT_QPA_PLATFORM")) == QLatin1String("phosphor")) {
        env.remove(QStringLiteral("QT_QPA_PLATFORM"));
    }
    if (!m_options.waylandDisplay.isEmpty()) {
        env.insert(QStringLiteral("WAYLAND_DISPLAY"), m_options.waylandDisplay);
    }
    if (!m_options.ipcSocketPath.isEmpty()) {
        env.insert(QStringLiteral("PHOSPHOR_SOCKET"), m_options.ipcSocketPath);
    }
    if (!m_options.placementSocketPath.isEmpty()) {
        env.insert(QStringLiteral("PHOSPHOR_PLACEMENT_SOCKET"), m_options.placementSocketPath);
    } else {
        // The inherited socket belongs to the session that Phosphor runs in.
        env.remove(QStringLiteral("PHOSPHOR_PLACEMENT_SOCKET"));
    }
    if (!m_options.currentDesktop.isEmpty()) {
        env.insert(QStringLiteral("XDG_CURRENT_DESKTOP"), m_options.currentDesktop);
    }
    env.insert(QStringLiteral("XDG_SESSION_TYPE"), QStringLiteral("wayland"));
    if (env.value(QStringLiteral("QT_QPA_PLATFORMTHEME")).isEmpty()) {
        env.insert(QStringLiteral("QT_QPA_PLATFORMTHEME"), QStringLiteral("xdgdesktopportal"));
    }
    if (!m_options.x11Display.isEmpty()) {
        env.insert(QStringLiteral("DISPLAY"), m_options.x11Display);
        if (!m_options.xauthorityPath.isEmpty()) {
            env.insert(QStringLiteral("XAUTHORITY"), m_options.xauthorityPath);
        } else {
            env.remove(QStringLiteral("XAUTHORITY"));
        }
    } else {
        env.remove(QStringLiteral("DISPLAY"));
        env.remove(QStringLiteral("XAUTHORITY"));
    }
    QString effectiveCursorTheme = m_options.cursorTheme;
    if (effectiveCursorTheme.isEmpty() && m_compositor) {
        effectiveCursorTheme = QString::fromStdString(m_compositor->effectiveCursorTheme());
    }
    if (!effectiveCursorTheme.isEmpty()) {
        env.insert(QStringLiteral("XCURSOR_THEME"), effectiveCursorTheme);
    } else {
        env.remove(QStringLiteral("XCURSOR_THEME"));
    }
    if (m_options.cursorSize > 0) {
        env.insert(QStringLiteral("XCURSOR_SIZE"), QString::number(std::clamp(m_options.cursorSize, 16, 96)));
    }
    if (m_compositor) {
        const AppearanceConfig& appearance = m_compositor->appearanceConfig();
        // No name for the bundled font: only the programs of the suite have it.
        if (!appearance.fixedWidthFont.empty()) {
            env.insert(QStringLiteral("PHOSPHOR_FIXED_FONT"), QString::fromStdString(appearance.fixedWidthFont));
        } else {
            env.remove(QStringLiteral("PHOSPHOR_FIXED_FONT"));
        }
        env.insert(QStringLiteral("PHOSPHOR_FIXED_FONT_SIZE"), QString::number(appearance.fixedWidthFontSize));
        if (!appearance.iconTheme.empty()) {
            env.insert(QStringLiteral("PHOSPHOR_ICON_THEME"), QString::fromStdString(appearance.iconTheme));
        }
        env.insert(QStringLiteral("PHOSPHOR_COLOR_SCHEME"),
                   QString::fromLatin1(portalColorSchemeName(appearance.portalColorScheme)));
    }
    for (auto it = m_extraEnvironment.cbegin(); it != m_extraEnvironment.cend(); ++it) {
        if (isValidEnvironmentName(it.key())) {
            env.insert(it.key(), it.value());
        }
    }
    return env;
}

bool SessionManager::requestLock()
{
    if (!m_options.enableLocking) {
        return false;
    }
    const bool orphaned = isLockOrphaned();
    if (isSessionLocked() && !orphaned) {
        return true;
    }
    const bool launched = launchLockCommand();
    if (launched && orphaned) {
        m_lockRestarts = 0;
        startLockRestartTimer();
    }
    return launched;
}

bool SessionManager::launchLockCommand()
{
    if (!m_options.enableLocking) {
        return false;
    }
    if (m_options.lockCommand.isEmpty() || m_options.lockCommand.first().isEmpty()) {
        qCWarning(lcPhosphorSession) << "Lock requested with empty lockCommand";
        return false;
    }
    const bool launched = launchDetachedProcess(m_options.lockCommand, childProcessEnvironment());
    if (!launched) {
        qCWarning(lcPhosphorSession) << "Failed to launch lock command:" << m_options.lockCommand;
    }
    return launched;
}

bool SessionManager::requestQuit()
{
    if (m_options.quitCallback) {
        m_options.quitCallback();
        return true;
    }
    QCoreApplication::quit();
    return true;
}

void SessionManager::checkStartupLockedHint()
{
    if (m_options.lockedHintReader) {
        if (m_options.lockedHintReader() && !isSessionLocked()) {
            lockAtStartup();
        }
        return;
    }
    if (m_options.connectLogind) {
        queryLogindLockedHintAsync();
    }
}

void SessionManager::handlePrepareForSleep(bool goingToSleep)
{
    if (goingToSleep) {
        if (!m_options.lockBeforeSleep) {
            m_waitingForSleepLock = false;
            m_sleepLockTimer.stop();
            releaseSleepInhibitor();
            return;
        }
        if (isSessionLocked()) {
            const bool pendingLatch = m_compositor && m_compositor->sessionLock().hasPendingLockedOutputs();
            if (!pendingLatch) {
                m_waitingForSleepLock = false;
                m_sleepLockTimer.stop();
                releaseSleepInhibitor();
                return;
            }
            if (!m_waitingForSleepLock) {
                m_waitingForSleepLock = true;
                const int timeoutMs = std::max(50, m_options.sleepLockTimeoutMs);
                m_sleepLockTimer.start(timeoutMs);
            }
            return;
        }
        if (m_waitingForSleepLock) {
            return;
        }
        m_waitingForSleepLock = true;
        if (!requestLock()) {
            // Do not hang suspend if the lock binary cannot be spawned.
            m_waitingForSleepLock = false;
            releaseSleepInhibitor();
            return;
        }
        // Guard against a synchronous lock latch occurring inside requestLock().
        if (!m_waitingForSleepLock) {
            return;
        }
        const int timeoutMs = std::max(50, m_options.sleepLockTimeoutMs);
        m_sleepLockTimer.start(timeoutMs);
        return;
    }

    // Resuming from sleep: wake outputs, notify user activity, and re-arm delay inhibitor.
    m_waitingForSleepLock = false;
    m_sleepLockTimer.stop();
    if (m_compositor) {
        m_compositor->turnAllOutputsOn();
        m_compositor->notifyUserActivity();
    }
    if (isLockOrphaned()) {
        (void)requestLock();
    }
    if (m_options.connectLogind || m_options.sleepInhibitorAcquirer) {
        acquireSleepInhibitor();
    }
}

void SessionManager::handleSessionLockedChanged(bool locked)
{
    if (locked && m_waitingForSleepLock) {
        m_waitingForSleepLock = false;
        m_sleepLockTimer.stop();
        releaseSleepInhibitor();
    }
    const bool changed = (locked != m_sessionLockedActive);
    m_sessionLockedActive = locked;
    if (changed) {
        m_lockedSinceNs = locked ? currentMonotonicNs() : 0ULL;
        syncLockedHint();
        emitScreenSaverActiveChanged(locked);
    }
    m_lockingAtStartup = false;
    if (!locked) {
        m_lockRestartTimer.stop();
        m_lockRestarts = 0;
    }
    Q_EMIT lockedChanged(locked);
    if (!locked && m_reloadCommandsPending) {
        m_reloadCommandsDelayBeganLocked = false;
        m_reloadCommandsTimer.start();
    }
}

void SessionManager::onDbusPrepareForSleep(bool goingToSleep)
{
    handlePrepareForSleep(goingToSleep);
}

void SessionManager::onSleepLockTimeout()
{
    if (!m_waitingForSleepLock) {
        return;
    }
    qCWarning(lcPhosphorSession) << "Timed out waiting for lock client before sleep; releasing delay inhibitor";
    m_waitingForSleepLock = false;
    releaseSleepInhibitor();
}

quint32 SessionManager::inhibitScreenSaver(const QString& ownerService, const QString& applicationName,
                                           const QString& reason)
{
    if (m_screenSaverInhibits.size() >= MaxScreenSaverInhibitsTotal) {
        qCWarning(lcPhosphorSession) << "Rejecting ScreenSaver inhibit: total cap reached";
        return 0;
    }
    if (!ownerService.isEmpty()) {
        std::size_t ownerCount = 0;
        for (const auto& [_, entry] : m_screenSaverInhibits) {
            if (entry.ownerService == ownerService) {
                ++ownerCount;
            }
        }
        if (ownerCount >= MaxScreenSaverInhibitsPerOwner) {
            qCWarning(lcPhosphorSession) << "Rejecting ScreenSaver inhibit: per-owner cap reached for" << ownerService;
            return 0;
        }
    }

    quint32 cookie = 0;
    for (std::size_t attempts = 0; attempts <= MaxScreenSaverInhibitsTotal + 1; ++attempts) {
        quint32 candidate = m_nextScreenSaverCookie++;
        if (candidate == 0) {
            candidate = m_nextScreenSaverCookie++;
        }
        if (m_screenSaverInhibits.find(candidate) == m_screenSaverInhibits.end()) {
            cookie = candidate;
            break;
        }
    }
    if (cookie == 0) {
        return 0;
    }

    const QString boundedApp = applicationName.left(MaxScreenSaverStringLength);
    const QString boundedReason = reason.left(MaxScreenSaverStringLength);
    m_screenSaverInhibits.emplace(cookie, ScreenSaverInhibitEntry{ownerService, boundedApp, boundedReason});

    if (m_screenSaverWatcher && !ownerService.isEmpty()) {
        m_screenSaverWatcher->addWatchedService(ownerService);
        // Close the vanish race: verify the peer is still registered after installing the watch rule.
        if (m_screenSaverRegistered) {
            QDBusConnection bus = QDBusConnection::sessionBus();
            if (QDBusConnectionInterface* const iface = bus.isConnected() ? bus.interface() : nullptr) {
                if (!iface->isServiceRegistered(ownerService)) {
                    removeScreenSaverInhibitsForOwner(ownerService);
                    removeScreenSaverThrottlesForOwner(ownerService);
                    return 0;
                }
            }
        }
    }
    syncExternalIdleInhibit();
    return cookie;
}

bool SessionManager::uninhibitScreenSaver(quint32 cookie, const QString& callerService)
{
    const auto it = m_screenSaverInhibits.find(cookie);
    if (it == m_screenSaverInhibits.end()) {
        return false;
    }
    if (!callerService.isEmpty() && !it->second.ownerService.isEmpty() && it->second.ownerService != callerService) {
        return false;
    }
    const QString owner = it->second.ownerService;
    m_screenSaverInhibits.erase(it);

    if (m_screenSaverWatcher && !owner.isEmpty() && !hasWatchedScreenSaverEntries(owner)) {
        m_screenSaverWatcher->removeWatchedService(owner);
    }
    syncExternalIdleInhibit();
    return true;
}

void SessionManager::removeScreenSaverInhibitsForOwner(const QString& ownerService)
{
    if (ownerService.isEmpty()) {
        return;
    }
    bool removed = false;
    for (auto it = m_screenSaverInhibits.begin(); it != m_screenSaverInhibits.end();) {
        if (it->second.ownerService == ownerService) {
            it = m_screenSaverInhibits.erase(it);
            removed = true;
        } else {
            ++it;
        }
    }
    if (m_screenSaverWatcher && !hasWatchedScreenSaverEntries(ownerService)) {
        m_screenSaverWatcher->removeWatchedService(ownerService);
    }
    if (removed) {
        syncExternalIdleInhibit();
    }
}

quint32 SessionManager::throttleScreenSaver(const QString& ownerService, const QString& applicationName,
                                            const QString& reason)
{
    if (m_screenSaverThrottles.size() >= MaxScreenSaverThrottlesTotal) {
        qCWarning(lcPhosphorSession) << "Rejecting ScreenSaver throttle: total cap reached";
        return 0;
    }
    if (!ownerService.isEmpty()) {
        std::size_t ownerCount = 0;
        for (const auto& [_, entry] : m_screenSaverThrottles) {
            if (entry.ownerService == ownerService) {
                ++ownerCount;
            }
        }
        if (ownerCount >= MaxScreenSaverThrottlesPerOwner) {
            qCWarning(lcPhosphorSession) << "Rejecting ScreenSaver throttle: per-owner cap reached for" << ownerService;
            return 0;
        }
    }

    quint32 cookie = 0;
    for (std::size_t attempts = 0; attempts <= MaxScreenSaverThrottlesTotal + 1; ++attempts) {
        quint32 candidate = m_nextScreenSaverThrottleCookie++;
        if (candidate == 0) {
            candidate = m_nextScreenSaverThrottleCookie++;
        }
        if (m_screenSaverThrottles.find(candidate) == m_screenSaverThrottles.end()) {
            cookie = candidate;
            break;
        }
    }
    if (cookie == 0) {
        return 0;
    }

    const QString boundedApp = applicationName.left(MaxScreenSaverStringLength);
    const QString boundedReason = reason.left(MaxScreenSaverStringLength);
    m_screenSaverThrottles.emplace(cookie, ScreenSaverInhibitEntry{ownerService, boundedApp, boundedReason});

    if (m_screenSaverWatcher && !ownerService.isEmpty()) {
        m_screenSaverWatcher->addWatchedService(ownerService);
        // Close the vanish race: verify the peer is still registered after installing the watch rule.
        if (m_screenSaverRegistered) {
            QDBusConnection bus = QDBusConnection::sessionBus();
            if (QDBusConnectionInterface* const iface = bus.isConnected() ? bus.interface() : nullptr) {
                if (!iface->isServiceRegistered(ownerService)) {
                    removeScreenSaverInhibitsForOwner(ownerService);
                    removeScreenSaverThrottlesForOwner(ownerService);
                    return 0;
                }
            }
        }
    }
    syncScreenSaverThrottleCount();
    return cookie;
}

bool SessionManager::unthrottleScreenSaver(quint32 cookie, const QString& callerService)
{
    const auto it = m_screenSaverThrottles.find(cookie);
    if (it == m_screenSaverThrottles.end()) {
        return false;
    }
    if (!callerService.isEmpty() && !it->second.ownerService.isEmpty() && it->second.ownerService != callerService) {
        return false;
    }
    const QString owner = it->second.ownerService;
    m_screenSaverThrottles.erase(it);

    if (m_screenSaverWatcher && !owner.isEmpty() && !hasWatchedScreenSaverEntries(owner)) {
        m_screenSaverWatcher->removeWatchedService(owner);
    }
    syncScreenSaverThrottleCount();
    return true;
}

void SessionManager::removeScreenSaverThrottlesForOwner(const QString& ownerService)
{
    if (ownerService.isEmpty()) {
        return;
    }
    bool removed = false;
    for (auto it = m_screenSaverThrottles.begin(); it != m_screenSaverThrottles.end();) {
        if (it->second.ownerService == ownerService) {
            it = m_screenSaverThrottles.erase(it);
            removed = true;
        } else {
            ++it;
        }
    }
    if (m_screenSaverWatcher && !hasWatchedScreenSaverEntries(ownerService)) {
        m_screenSaverWatcher->removeWatchedService(ownerService);
    }
    if (removed) {
        syncScreenSaverThrottleCount();
    }
}

void SessionManager::simulateUserActivity()
{
    if (m_compositor) {
        m_compositor->notifyUserActivity(UserActivity::Other);
    }
}

bool SessionManager::isScreenSaverActive() const noexcept
{
    return isSessionLocked();
}

quint32 SessionManager::screenSaverActiveTimeSec() const noexcept
{
    if (!isSessionLocked() || m_lockedSinceNs == 0ULL) {
        return 0;
    }
    const std::uint64_t nowNs = currentMonotonicNs();
    if (nowNs <= m_lockedSinceNs) {
        return 0;
    }
    const std::uint64_t elapsedSec = (nowNs - m_lockedSinceNs) / 1'000'000'000ULL;
    return static_cast<quint32>(
        std::min<std::uint64_t>(elapsedSec, static_cast<std::uint64_t>(std::numeric_limits<quint32>::max())));
}

quint32 SessionManager::sessionIdleTimeSec() const noexcept
{
    if (!m_compositor) {
        return 0;
    }
    const std::uint64_t lastNs = m_compositor->idle().lastActivityNs();
    if (lastNs == 0ULL) {
        return 0;
    }
    const std::uint64_t nowNs = m_compositor->currentMonotonicNs();
    if (nowNs <= lastNs) {
        return 0;
    }
    const std::uint64_t elapsedSec = (nowNs - lastNs) / 1'000'000'000ULL;
    return static_cast<quint32>(
        std::min<std::uint64_t>(elapsedSec, static_cast<std::uint64_t>(std::numeric_limits<quint32>::max())));
}

bool SessionManager::setScreenSaverActive(bool active)
{
    if (active) {
        if (isSessionLocked()) {
            return true;
        }
        return requestLock();
    }
    if (isSessionLocked()) {
        // Security: never allow D-Bus SetActive(false) to unlock an authenticated session lock.
        return false;
    }
    simulateUserActivity();
    return true;
}

std::uint64_t SessionManager::currentMonotonicNs() const noexcept
{
    if (m_compositor) {
        return m_compositor->currentMonotonicNs();
    }
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
}

bool SessionManager::hasWatchedScreenSaverEntries(const QString& ownerService) const noexcept
{
    const auto matchesOwner = [&ownerService](const auto& kv) {
        return kv.second.ownerService == ownerService;
    };
    return std::any_of(m_screenSaverInhibits.begin(), m_screenSaverInhibits.end(), matchesOwner)
        || std::any_of(m_screenSaverThrottles.begin(), m_screenSaverThrottles.end(), matchesOwner);
}

void SessionManager::syncExternalIdleInhibit()
{
    const auto count = static_cast<std::uint32_t>(m_screenSaverInhibits.size());
    if (m_compositor) {
        m_compositor->idle().setExternalInhibitCount(count + static_cast<std::uint32_t>(m_idleHolds.size()));
    }
    if (count != m_lastEmittedInhibitCount) {
        m_lastEmittedInhibitCount = count;
        Q_EMIT screenSaverInhibitCountChanged(count);
    }
    syncIdleState();
}

SessionManager::IdleState SessionManager::idleState() const
{
    if (!m_compositor) {
        return {};
    }
    const ExtIdleGlobal& idle = m_compositor->idle();
    const std::uint32_t count = idle.externalInhibitCount() + idle.surfaceInhibitorCount();
    return {.idle = idle.isInternalWatcherIdle(m_idleLockWatcherId) || idle.isInternalWatcherIdle(m_idleDpmsWatcherId),
            .inhibited = count > 0,
            .inhibitorCount = count};
}

void SessionManager::syncIdleState()
{
    const IdleState state = idleState();
    if (std::exchange(m_idleState, state) != state) {
        Q_EMIT idleStateChanged();
    }
}

void SessionManager::onCompositorIdleChanged(void* userData)
{
    static_cast<SessionManager*>(userData)->syncIdleState();
}

std::vector<IdleInhibitor> SessionManager::idleInhibitors() const
{
    std::vector<IdleInhibitor> inhibitors = m_idleHolds.list();
    std::vector<quint32> cookies;
    cookies.reserve(m_screenSaverInhibits.size());
    for (const auto& [cookie, _] : m_screenSaverInhibits) {
        cookies.push_back(cookie);
    }
    std::ranges::sort(cookies);
    for (const quint32 cookie : cookies) {
        const ScreenSaverInhibitEntry& entry = m_screenSaverInhibits.at(cookie);
        inhibitors.push_back({.id = QStringLiteral("dbus-%1").arg(cookie),
                              .app = entry.applicationName,
                              .kind = QStringLiteral("dbus"),
                              .reason = entry.reason});
    }
    if (!m_compositor) {
        return inhibitors;
    }
    for (const ExtIdleGlobal::SurfaceInhibitor& inhibitor : m_compositor->idle().surfaceInhibitors()) {
        const ViewCold* const view = m_compositor->views().cold(m_compositor->viewIdFromSurface(inhibitor.surface));
        const QString appId = view ? QString::fromStdString(view->appId) : QString();
        // The protocol has no reason.
        inhibitors.push_back({.id = QStringLiteral("wayland-%1").arg(inhibitor.id),
                              .app = appId.isEmpty() ? processName(inhibitor.pid) : appId,
                              .kind = QStringLiteral("wayland"),
                              .reason = {}});
    }
    return inhibitors;
}

std::expected<QString, QString> SessionManager::inhibitIdle(const IdleHolds::Request& request)
{
    if (!m_running) {
        return std::unexpected(QStringLiteral("The session does not run"));
    }
    return m_idleHolds.add(request);
}

bool SessionManager::releaseIdle(const QString& id)
{
    return m_idleHolds.release(id);
}

void SessionManager::releaseIdleHoldsOf(quint64 connection)
{
    m_idleHolds.releaseConnection(connection);
}

std::expected<void, QString> SessionManager::claimIdle(quint64 connection, const QString& app)
{
    if (!m_running) {
        return std::unexpected(QStringLiteral("The session does not run"));
    }
    if (connection == 0) {
        return std::unexpected(QStringLiteral("The claim needs a connection that can end"));
    }
    if (!std::ranges::contains(m_idleClaims, connection, &IdleClaim::connection)) {
        m_idleClaims.push_back({.connection = connection, .app = app});
        syncIdleWatchers();
        if (m_idleClaims.size() == 1) {
            Q_EMIT idleClaimChanged();
        }
    }
    return {};
}

void SessionManager::releaseIdleClaimOf(quint64 connection)
{
    const QString claimedBy = idleClaimedBy();
    if (std::erase_if(m_idleClaims,
                      [connection](const IdleClaim& claim) {
                          return claim.connection == connection;
                      })
        == 0) {
        return;
    }
    syncIdleWatchers();
    if (m_idleClaims.empty() || idleClaimedBy() != claimedBy) {
        Q_EMIT idleClaimChanged();
    }
}

bool SessionManager::isIdleClaimed() const noexcept
{
    return !m_idleClaims.empty();
}

QString SessionManager::idleClaimedBy() const
{
    return m_idleClaims.empty() ? QString() : m_idleClaims.front().app;
}

void SessionManager::syncScreenSaverThrottleCount()
{
    const auto count = static_cast<std::uint32_t>(m_screenSaverThrottles.size());
    if (count != m_lastEmittedThrottleCount) {
        m_lastEmittedThrottleCount = count;
        Q_EMIT screenSaverThrottleCountChanged(count);
    }
}

void SessionManager::emitScreenSaverActiveChanged(bool active)
{
    const QPointer<SessionManager> self(this);
    if (m_screenSaverRegistered) {
        if (m_screenSaverBridge) {
            Q_EMIT m_screenSaverBridge->ActiveChanged(active);
            if (!self) {
                return;
            }
        }
        if (m_screenSaverRegistered && m_screenSaverAliasRegistered && m_screenSaverAliasBridge) {
            Q_EMIT m_screenSaverAliasBridge->ActiveChanged(active);
            if (!self) {
                return;
            }
        }
    }
    Q_EMIT screenSaverActiveChanged(active);
}

QVariantMap SessionManager::statusMap() const
{
    QVariantMap map;
    map.insert(QStringLiteral("running"), m_running);
    map.insert(QStringLiteral("fullSession"), m_options.connectLogind);
    map.insert(QStringLiteral("locked"), isSessionLocked());
    map.insert(QStringLiteral("waylandDisplay"), m_options.waylandDisplay);
    map.insert(QStringLiteral("ipcSocketPath"), m_options.ipcSocketPath);
    map.insert(QStringLiteral("x11Display"), m_options.x11Display);
    map.insert(QStringLiteral("currentDesktop"), m_options.currentDesktop);
    map.insert(QStringLiteral("lockCommand"), m_options.lockCommand);
    map.insert(QStringLiteral("lockBeforeSleep"), m_options.lockBeforeSleep);
    map.insert(QStringLiteral("idleLockTimeoutSec"), m_options.idleLockTimeoutSec);
    map.insert(QStringLiteral("idleDpmsTimeoutSec"), m_options.idleDpmsTimeoutSec);
    map.insert(QStringLiteral("sleepInhibitorHeld"), isSleepInhibitorHeld());
    map.insert(QStringLiteral("waitingForSleepLock"), m_waitingForSleepLock);
    map.insert(QStringLiteral("screenSaverInhibitCount"), static_cast<int>(m_screenSaverInhibits.size()));
    map.insert(QStringLiteral("screenSaverThrottleCount"), static_cast<int>(m_screenSaverThrottles.size()));
    map.insert(QStringLiteral("idleClaimed"), isIdleClaimed());
    map.insert(QStringLiteral("idleClaimedBy"), idleClaimedBy());
    const IdleState idle = idleState();
    map.insert(QStringLiteral("idle"), idle.idle);
    map.insert(QStringLiteral("idleInhibited"), idle.inhibited);
    map.insert(QStringLiteral("idleInhibitorCount"), static_cast<int>(idle.inhibitorCount));
    return map;
}

QStringList SessionManager::defaultAutostartSearchDirs()
{
    QStringList dirs;
    const QString configHome = QStandardPaths::writableLocation(QStandardPaths::ConfigLocation);
    if (!configHome.isEmpty()) {
        dirs.append(QDir(configHome).filePath(QStringLiteral("autostart")));
    }

    const QString configDirsEnv = qEnvironmentVariable("XDG_CONFIG_DIRS");
    const QStringList systemBases = configDirsEnv.isEmpty() ? QStringList{QStringLiteral("/etc/xdg")}
                                                            : configDirsEnv.split(QLatin1Char(':'), Qt::SkipEmptyParts);
    for (const QString& base : systemBases) {
        const QString candidate = QDir(base).filePath(QStringLiteral("autostart"));
        if (!dirs.contains(candidate)) {
            dirs.append(candidate);
        }
    }
    return dirs;
}

QStringList SessionManager::parseDesktopExec(const QString& execLine, const QString& name, const QString& icon,
                                             const QString& filePath)
{
    QStringList rawTokens;
    QString current;
    bool inQuotes = false;
    bool escaped = false;
    bool hasToken = false;

    for (const QChar ch : execLine) {
        if (escaped) {
            current.append(ch);
            escaped = false;
            hasToken = true;
            continue;
        }
        if (ch == QLatin1Char('\\')) {
            escaped = true;
            hasToken = true;
            continue;
        }
        if (ch == QLatin1Char('"')) {
            inQuotes = !inQuotes;
            hasToken = true;
            continue;
        }
        if (!inQuotes && ch.isSpace()) {
            if (hasToken) {
                rawTokens.append(current);
                current.clear();
                hasToken = false;
            }
            continue;
        }
        current.append(ch);
        hasToken = true;
    }
    if (hasToken) {
        rawTokens.append(current);
    }

    QStringList result;
    result.reserve(rawTokens.size());
    for (const QString& token : rawTokens) {
        if (token == QLatin1String("%f") || token == QLatin1String("%F") || token == QLatin1String("%u")
            || token == QLatin1String("%U") || token == QLatin1String("%d") || token == QLatin1String("%D")
            || token == QLatin1String("%n") || token == QLatin1String("%N") || token == QLatin1String("%v")
            || token == QLatin1String("%m")) {
            continue;
        }
        if (token == QLatin1String("%i")) {
            if (!icon.isEmpty()) {
                result.append(QStringLiteral("--icon"));
                result.append(icon);
            }
            continue;
        }
        if (token == QLatin1String("%c")) {
            if (!name.isEmpty()) {
                result.append(name);
            }
            continue;
        }
        if (token == QLatin1String("%k")) {
            if (!filePath.isEmpty()) {
                result.append(filePath);
            }
            continue;
        }

        // Expand inline %% and strip inline field codes.
        QString expanded;
        expanded.reserve(token.size());
        for (qsizetype i = 0; i < token.size(); ++i) {
            if (token[i] == QLatin1Char('%') && i + 1 < token.size()) {
                const QChar code = token[i + 1];
                if (code == QLatin1Char('%')) {
                    expanded.append(QLatin1Char('%'));
                    ++i;
                    continue;
                }
                if (code == QLatin1Char('c')) {
                    expanded.append(name);
                    ++i;
                    continue;
                }
                if (code == QLatin1Char('k')) {
                    expanded.append(filePath);
                    ++i;
                    continue;
                }
                if (code == QLatin1Char('f') || code == QLatin1Char('F') || code == QLatin1Char('u')
                    || code == QLatin1Char('U') || code == QLatin1Char('i') || code == QLatin1Char('d')
                    || code == QLatin1Char('D') || code == QLatin1Char('n') || code == QLatin1Char('N')
                    || code == QLatin1Char('v') || code == QLatin1Char('m')) {
                    ++i;
                    continue;
                }
            }
            expanded.append(token[i]);
        }
        if (!expanded.isEmpty()) {
            result.append(expanded);
        }
    }
    return result;
}

std::vector<AutostartEntry> SessionManager::discoverAutostartEntries(const QStringList& searchDirs,
                                                                     const QString& currentDesktop)
{
    std::vector<AutostartEntry> entries;
    std::unordered_set<std::string> seenIds;
    const QStringList desktopTokens = currentDesktop.split(QLatin1Char(':'), Qt::SkipEmptyParts);

    for (const QString& dirPath : searchDirs) {
        QDir dir(dirPath);
        if (!dir.exists()) {
            continue;
        }
        const QFileInfoList files =
            dir.entryInfoList(QStringList{QStringLiteral("*.desktop")}, QDir::Files | QDir::Readable, QDir::Name);
        for (const QFileInfo& fi : files) {
            const QString fileName = fi.fileName();
            const std::string key = fileName.toStdString();
            if (!seenIds.insert(key).second) {
                // Masked by a higher-precedence directory (e.g. $XDG_CONFIG_HOME/autostart).
                continue;
            }

            QFile file(fi.absoluteFilePath());
            if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
                continue;
            }

            bool inDesktopEntry = false;
            bool hidden = false;
            bool gnomeAutostartEnabled = true;
            QString type;
            QString name;
            QString icon;
            QString execLine;
            QString tryExec;
            QString workDir;
            QString onlyShowIn;
            QString notShowIn;

            QTextStream in(&file);
            while (!in.atEnd()) {
                const QString line = in.readLine().trimmed();
                if (line.isEmpty() || line.startsWith(QLatin1Char('#'))) {
                    continue;
                }
                if (line.startsWith(QLatin1Char('[')) && line.endsWith(QLatin1Char(']'))) {
                    if (inDesktopEntry) {
                        break;
                    }
                    inDesktopEntry = (line == QLatin1String("[Desktop Entry]"));
                    continue;
                }
                if (!inDesktopEntry) {
                    continue;
                }
                const qsizetype eq = line.indexOf(QLatin1Char('='));
                if (eq <= 0) {
                    continue;
                }
                const QString k = line.left(eq).trimmed();
                const QString v = line.mid(eq + 1).trimmed();
                if (k == QLatin1String("Type")) {
                    type = v;
                } else if (k == QLatin1String("Name")) {
                    name = v;
                } else if (k == QLatin1String("Icon")) {
                    icon = v;
                } else if (k == QLatin1String("Exec")) {
                    execLine = v;
                } else if (k == QLatin1String("TryExec")) {
                    tryExec = v;
                } else if (k == QLatin1String("Path")) {
                    workDir = v;
                } else if (k == QLatin1String("Hidden")) {
                    hidden = (v.compare(QLatin1String("true"), Qt::CaseInsensitive) == 0);
                } else if (k == QLatin1String("X-GNOME-Autostart-enabled")) {
                    gnomeAutostartEnabled = (v.compare(QLatin1String("false"), Qt::CaseInsensitive) != 0);
                } else if (k == QLatin1String("OnlyShowIn")) {
                    onlyShowIn = v;
                } else if (k == QLatin1String("NotShowIn")) {
                    notShowIn = v;
                }
            }

            if (hidden || !gnomeAutostartEnabled) {
                continue;
            }
            if (!type.isEmpty() && type != QLatin1String("Application")) {
                continue;
            }
            if (!onlyShowIn.isEmpty() && !desktopListContainsAny(onlyShowIn, desktopTokens)) {
                continue;
            }
            if (!notShowIn.isEmpty() && desktopListContainsAny(notShowIn, desktopTokens)) {
                continue;
            }
            if (!tryExecAvailable(tryExec)) {
                continue;
            }

            const QStringList args = parseDesktopExec(execLine, name, icon, fi.absoluteFilePath());
            if (args.isEmpty()) {
                continue;
            }

            AutostartEntry entry;
            entry.id = fileName;
            entry.filePath = fi.absoluteFilePath();
            entry.name = name;
            entry.execArgs = args;
            entry.workingDirectory = workDir;
            entries.push_back(std::move(entry));
        }
    }

    return entries;
}

void SessionManager::exportActivationEnvironment(bool startTarget)
{
    const QProcessEnvironment env = childProcessEnvironment();
    QStringList vars{
        QStringLiteral("WAYLAND_DISPLAY"),
        QStringLiteral("XDG_CURRENT_DESKTOP"),
        QStringLiteral("XDG_SESSION_TYPE"),
    };
    if (env.contains(QStringLiteral("QT_QPA_PLATFORMTHEME"))) {
        vars.append(QStringLiteral("QT_QPA_PLATFORMTHEME"));
    }
    m_injectedQtPlatformTheme = qEnvironmentVariableIsEmpty("QT_QPA_PLATFORMTHEME")
        && !m_extraEnvironment.contains(QStringLiteral("QT_QPA_PLATFORMTHEME"));
    if (!m_options.ipcSocketPath.isEmpty()) {
        vars.append(QStringLiteral("PHOSPHOR_SOCKET"));
    }
    if (!m_options.placementSocketPath.isEmpty()) {
        vars.append(QStringLiteral("PHOSPHOR_PLACEMENT_SOCKET"));
    }
    if (!m_options.x11Display.isEmpty()) {
        vars.append(QStringLiteral("DISPLAY"));
        if (!m_options.xauthorityPath.isEmpty()) {
            vars.append(QStringLiteral("XAUTHORITY"));
        }
    }
    if (env.contains(QStringLiteral("XCURSOR_THEME"))) {
        vars.append(QStringLiteral("XCURSOR_THEME"));
    }
    if (m_options.cursorSize > 0) {
        vars.append(QStringLiteral("XCURSOR_SIZE"));
    }
    for (const QLatin1String key : {QLatin1String("PHOSPHOR_FIXED_FONT"), QLatin1String("PHOSPHOR_FIXED_FONT_SIZE"),
                                    QLatin1String("PHOSPHOR_ICON_THEME"), QLatin1String("PHOSPHOR_COLOR_SCHEME")}) {
        const QString k(key);
        if (env.contains(k) && !vars.contains(k)) {
            vars.append(k);
        }
    }
    for (auto it = m_extraEnvironment.cbegin(); it != m_extraEnvironment.cend(); ++it) {
        if (isValidEnvironmentName(it.key()) && !vars.contains(it.key())) {
            vars.append(it.key());
        }
    }

    // The export only sets variables. The name of a font that is now the default must go away.
    QStringList cleared;
    for (const QString& key : std::as_const(m_exportedFontVariables)) {
        if (!vars.contains(key)) {
            cleared.append(key);
        }
    }
    // The socket of a session that crashed, or of the process that holds it, is not the one of this session.
    if (startTarget && m_options.placementSocketPath.isEmpty()) {
        cleared.append(QStringLiteral("PHOSPHOR_PLACEMENT_SOCKET"));
    }
    unsetActivationVariables(cleared);
    m_exportedFontVariables.clear();
    for (const QString& key : fontVariables()) {
        if (vars.contains(key)) {
            m_exportedFontVariables.append(key);
        }
    }

    // Order: import environment into D-Bus and systemd --user BEFORE starting phosphor-session.target
    // so portal and user services always see WAYLAND_DISPLAY, XDG_CURRENT_DESKTOP, and PHOSPHOR_SOCKET.
    enqueueHelper(QStringLiteral("dbus-update-activation-environment"), QStringList{QStringLiteral("--systemd")} + vars,
                  env);
    enqueueHelper(QStringLiteral("systemctl"),
                  QStringList{QStringLiteral("--user"), QStringLiteral("import-environment")} + vars, env);
    if (startTarget) {
        enqueueHelper(QStringLiteral("systemctl"),
                      QStringList{QStringLiteral("--user"), QStringLiteral("start"), QStringLiteral("--no-block"),
                                  QStringLiteral("phosphor-session.target")},
                      env);
    }
    m_environmentExported = true;
}

void SessionManager::unsetActivationVariables(const QStringList& keys)
{
    if (keys.isEmpty()) {
        return;
    }
    enqueueHelper(QStringLiteral("systemctl"),
                  QStringList{QStringLiteral("--user"), QStringLiteral("unset-environment")} + keys,
                  childProcessEnvironment());
}

void SessionManager::unsetActivationEnvironment(const QStringList& more)
{
    const QProcessEnvironment env = childProcessEnvironment();
    QStringList unsetArgs{
        QStringLiteral("systemctl"),
        QStringLiteral("--user"),
        QStringLiteral("unset-environment"),
        QStringLiteral("WAYLAND_DISPLAY"),
        QStringLiteral("DISPLAY"),
        QStringLiteral("XAUTHORITY"),
        QStringLiteral("PHOSPHOR_SOCKET"),
        QStringLiteral("PHOSPHOR_PLACEMENT_SOCKET"),
        QStringLiteral("XCURSOR_THEME"),
        QStringLiteral("XCURSOR_SIZE"),
        QStringLiteral("PHOSPHOR_FIXED_FONT"),
        QStringLiteral("PHOSPHOR_FIXED_FONT_SIZE"),
        QStringLiteral("PHOSPHOR_ICON_THEME"),
        QStringLiteral("PHOSPHOR_COLOR_SCHEME"),
    };
    if (m_injectedQtPlatformTheme && !unsetArgs.contains(QStringLiteral("QT_QPA_PLATFORMTHEME"))) {
        unsetArgs.append(QStringLiteral("QT_QPA_PLATFORMTHEME"));
    }
    m_injectedQtPlatformTheme = false;
    for (auto it = m_extraEnvironment.cbegin(); it != m_extraEnvironment.cend(); ++it) {
        if (isValidEnvironmentName(it.key()) && !unsetArgs.contains(it.key())) {
            unsetArgs.append(it.key());
        }
    }
    for (const QString& key : more) {
        if (!unsetArgs.contains(key)) {
            unsetArgs.append(key);
        }
    }
    const QStringList stopArgs{
        QStringLiteral("systemctl"),
        QStringLiteral("--user"),
        QStringLiteral("stop"),
        QStringLiteral("--no-block"),
        QStringLiteral("phosphor-session.target"),
    };
    // Use detached helpers during shutdown so logout completes cleanly even as QCoreApplication exits.
    if (m_options.processLauncher) {
        (void)m_options.processLauncher(stopArgs, env, {});
        (void)m_options.processLauncher(unsetArgs, env, {});
        return;
    }
    (void)launchDetachedProcess(stopArgs, env);
    (void)launchDetachedProcess(unsetArgs, env);
}

void SessionManager::launchAutostartEntries()
{
    const QStringList searchDirs =
        m_options.autostartSearchDirs.isEmpty() ? defaultAutostartSearchDirs() : m_options.autostartSearchDirs;
    const auto entries = discoverAutostartEntries(searchDirs, m_options.currentDesktop);
    const QProcessEnvironment env = childProcessEnvironment();
    for (const AutostartEntry& entry : entries) {
        if (!launchDetachedProcess(entry.execArgs, env, entry.workingDirectory)) {
            qCWarning(lcPhosphorSession) << "Failed to launch autostart entry:" << entry.id << entry.execArgs;
        }
    }
}

void SessionManager::setupLogind()
{
    QDBusConnection bus = QDBusConnection::systemBus();
    if (!bus.isConnected()) {
        qCWarning(lcPhosphorSession) << "System D-Bus unavailable; skipping logind sleep inhibitor";
        return;
    }
    m_logindConnected = bus.connect(m_options.logindService, m_options.logindObjectPath,
                                    QStringLiteral("org.freedesktop.login1.Manager"), QStringLiteral("PrepareForSleep"),
                                    this, SLOT(onDbusPrepareForSleep(bool)));
    if (!m_logindConnected) {
        qCWarning(lcPhosphorSession) << "Failed to subscribe to logind PrepareForSleep signal";
    }
    acquireSleepInhibitor();
}

void SessionManager::teardownLogind()
{
    if (!m_logindConnected) {
        return;
    }
    QDBusConnection bus = QDBusConnection::systemBus();
    if (bus.isConnected()) {
        bus.disconnect(m_options.logindService, m_options.logindObjectPath,
                       QStringLiteral("org.freedesktop.login1.Manager"), QStringLiteral("PrepareForSleep"), this,
                       SLOT(onDbusPrepareForSleep(bool)));
    }
    m_logindConnected = false;
}

void SessionManager::acquireSleepInhibitor()
{
    releaseSleepInhibitor();
    const std::uint64_t inhibitGen = ++m_sleepInhibitorGeneration;
    if (m_options.sleepInhibitorAcquirer) {
        m_sleepInhibitorFd = m_options.sleepInhibitorAcquirer();
        return;
    }

    QDBusConnection bus = QDBusConnection::systemBus();
    if (!bus.isConnected()) {
        return;
    }
    QDBusMessage msg =
        QDBusMessage::createMethodCall(m_options.logindService, m_options.logindObjectPath,
                                       QStringLiteral("org.freedesktop.login1.Manager"), QStringLiteral("Inhibit"));
    msg << QStringLiteral("sleep") << QStringLiteral("Phosphor") << QStringLiteral("Lock screen before suspend")
        << QStringLiteral("delay");

    const std::uint64_t gen = m_sessionGeneration;
    auto* watcher = new QDBusPendingCallWatcher(bus.asyncCall(msg), this);
    QObject::connect(watcher, &QDBusPendingCallWatcher::finished, this,
                     [this, gen, inhibitGen](QDBusPendingCallWatcher* w) {
                         w->deleteLater();
                         QDBusPendingReply<QDBusUnixFileDescriptor> reply(*w);
                         if (!reply.isValid() || !reply.value().isValid()) {
                             qCWarning(lcPhosphorSession)
                                 << "Failed to acquire logind sleep delay inhibitor:" << reply.error().message();
                             return;
                         }
                         if (!m_running || m_sessionGeneration != gen || m_sleepInhibitorGeneration != inhibitGen
                             || m_waitingForSleepLock) {
                             return;
                         }
                         if (m_sleepInhibitorFd >= 0) {
                             ::close(m_sleepInhibitorFd);
                             m_sleepInhibitorFd = -1;
                         }
                         const int dupFd = ::fcntl(reply.value().fileDescriptor(), F_DUPFD_CLOEXEC, 0);
                         if (dupFd >= 0) {
                             m_sleepInhibitorFd = dupFd;
                         }
                     });
}

void SessionManager::releaseSleepInhibitor() noexcept
{
    ++m_sleepInhibitorGeneration;
    if (m_sleepInhibitorFd >= 0) {
        ::close(m_sleepInhibitorFd);
        m_sleepInhibitorFd = -1;
    }
}

void SessionManager::queryLogindLockedHintAsync()
{
    QDBusConnection bus = QDBusConnection::systemBus();
    if (!bus.isConnected()) {
        return;
    }

    const std::uint64_t gen = m_sessionGeneration;
    const auto lookupByPid = [this, gen]() {
        QDBusConnection sysBus = QDBusConnection::systemBus();
        if (!sysBus.isConnected()) {
            return;
        }
        QDBusMessage msg = QDBusMessage::createMethodCall(m_options.logindService, m_options.logindObjectPath,
                                                          QStringLiteral("org.freedesktop.login1.Manager"),
                                                          QStringLiteral("GetSessionByPID"));
        msg << static_cast<quint32>(::getpid());
        auto* watcher = new QDBusPendingCallWatcher(sysBus.asyncCall(msg), this);
        QObject::connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, gen](QDBusPendingCallWatcher* w) {
            w->deleteLater();
            if (!m_running || m_sessionGeneration != gen) {
                return;
            }
            QDBusPendingReply<QDBusObjectPath> reply(*w);
            if (reply.isValid() && !reply.value().path().isEmpty()) {
                querySessionLockedHintProperty(reply.value().path());
            }
        });
    };

    const QString envSessionId = qEnvironmentVariable("XDG_SESSION_ID");
    if (!envSessionId.isEmpty()) {
        QDBusMessage msg = QDBusMessage::createMethodCall(m_options.logindService, m_options.logindObjectPath,
                                                          QStringLiteral("org.freedesktop.login1.Manager"),
                                                          QStringLiteral("GetSession"));
        msg << envSessionId;
        auto* watcher = new QDBusPendingCallWatcher(bus.asyncCall(msg), this);
        QObject::connect(watcher, &QDBusPendingCallWatcher::finished, this,
                         [this, gen, lookupByPid](QDBusPendingCallWatcher* w) {
                             w->deleteLater();
                             if (!m_running || m_sessionGeneration != gen) {
                                 return;
                             }
                             QDBusPendingReply<QDBusObjectPath> reply(*w);
                             if (reply.isValid() && !reply.value().path().isEmpty()) {
                                 querySessionLockedHintProperty(reply.value().path());
                             } else {
                                 lookupByPid();
                             }
                         });
        return;
    }

    lookupByPid();
}

void SessionManager::querySessionLockedHintProperty(const QString& sessionPath)
{
    QDBusConnection bus = QDBusConnection::systemBus();
    if (!bus.isConnected() || sessionPath.isEmpty()) {
        return;
    }
    QDBusMessage msg = QDBusMessage::createMethodCall(
        m_options.logindService, sessionPath, QStringLiteral("org.freedesktop.DBus.Properties"), QStringLiteral("Get"));
    msg << QStringLiteral("org.freedesktop.login1.Session") << QStringLiteral("LockedHint");

    const std::uint64_t gen = m_sessionGeneration;
    auto* watcher = new QDBusPendingCallWatcher(bus.asyncCall(msg), this);
    QObject::connect(watcher, &QDBusPendingCallWatcher::finished, this,
                     [this, gen, sessionPath](QDBusPendingCallWatcher* w) {
                         w->deleteLater();
                         if (!m_running || m_sessionGeneration != gen) {
                             return;
                         }
                         QDBusPendingReply<QDBusVariant> reply(*w);
                         m_lockedHint = reply.isValid() && reply.value().variant().toBool();
                         m_logindSessionPath = sessionPath;
                         if (m_lockedHint && !isSessionLocked()) {
                             // The hint stays set until the lock client locks the session and the user unlocks it.
                             lockAtStartup();
                             return;
                         }
                         syncLockedHint();
                     });
}

void SessionManager::syncLockedHint()
{
    // A lock that does not cover all outputs yet is no reason to clear the hint.
    const bool locking = isSessionLocked() && !m_sessionLockedActive;
    if (m_logindSessionPath.isEmpty() || locking || m_lockedHint == m_sessionLockedActive) {
        return;
    }
    QDBusConnection bus = QDBusConnection::systemBus();
    if (!bus.isConnected()) {
        return;
    }
    m_lockedHint = m_sessionLockedActive;
    QDBusMessage msg = QDBusMessage::createMethodCall(m_options.logindService, m_logindSessionPath,
                                                      QStringLiteral("org.freedesktop.login1.Session"),
                                                      QStringLiteral("SetLockedHint"));
    msg << m_lockedHint;
    auto* watcher = new QDBusPendingCallWatcher(bus.asyncCall(msg), this);
    QObject::connect(watcher, &QDBusPendingCallWatcher::finished, this, [](QDBusPendingCallWatcher* w) {
        w->deleteLater();
        if (w->isError()) {
            qCWarning(lcPhosphorSession) << "Failed to set the logind LockedHint:" << w->error().message();
        }
    });
}

void SessionManager::setupScreenSaverBridge()
{
    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) {
        qCWarning(lcPhosphorSession) << "Session D-Bus unavailable; skipping org.freedesktop.ScreenSaver bridge";
        return;
    }

    m_screenSaverBridge = std::make_unique<ScreenSaverBridgeObject>(this);
    m_screenSaverAliasBridge = std::make_unique<ScreenSaverBridgeObject>(this);
    m_screenSaverWatcher = std::make_unique<QDBusServiceWatcher>(nullptr);
    m_screenSaverWatcher->setConnection(bus);
    m_screenSaverWatcher->setWatchMode(QDBusServiceWatcher::WatchForUnregistration);
    QObject::connect(m_screenSaverWatcher.get(), &QDBusServiceWatcher::serviceUnregistered, this,
                     [this](const QString& service) {
                         removeScreenSaverInhibitsForOwner(service);
                         removeScreenSaverThrottlesForOwner(service);
                     });

    const auto flags = QDBusConnection::ExportScriptableSlots | QDBusConnection::ExportScriptableSignals;
    const bool regPrimary =
        bus.registerObject(QStringLiteral("/org/freedesktop/ScreenSaver"), m_screenSaverBridge.get(), flags);
    const bool regAlias = bus.registerObject(QStringLiteral("/ScreenSaver"), m_screenSaverAliasBridge.get(), flags);
    if (!regPrimary || !bus.registerService(QStringLiteral("org.freedesktop.ScreenSaver"))) {
        qCWarning(lcPhosphorSession) << "Could not claim org.freedesktop.ScreenSaver on session D-Bus";
        if (regPrimary) {
            bus.unregisterObject(QStringLiteral("/org/freedesktop/ScreenSaver"));
        }
        if (regAlias) {
            bus.unregisterObject(QStringLiteral("/ScreenSaver"));
        }
        m_screenSaverWatcher.reset();
        m_screenSaverAliasBridge.reset();
        m_screenSaverBridge.reset();
        return;
    }
    m_screenSaverRegistered = true;
    m_screenSaverAliasRegistered = regAlias;
}

void SessionManager::teardownScreenSaverBridge()
{
    if (!m_screenSaverRegistered) {
        m_screenSaverWatcher.reset();
        m_screenSaverAliasBridge.reset();
        m_screenSaverBridge.reset();
        return;
    }
    QDBusConnection bus = QDBusConnection::sessionBus();
    if (bus.isConnected()) {
        bus.unregisterObject(QStringLiteral("/org/freedesktop/ScreenSaver"));
        if (m_screenSaverAliasRegistered) {
            bus.unregisterObject(QStringLiteral("/ScreenSaver"));
        }
        (void)bus.unregisterService(QStringLiteral("org.freedesktop.ScreenSaver"));
    }
    m_screenSaverRegistered = false;
    m_screenSaverAliasRegistered = false;
    m_screenSaverWatcher.reset();
    m_screenSaverAliasBridge.reset();
    m_screenSaverBridge.reset();
}

bool SessionManager::launchDetachedProcess(const QStringList& args, const QProcessEnvironment& env,
                                           const QString& workDir)
{
    if (args.isEmpty() || args.first().isEmpty()) {
        return false;
    }
    if (m_options.processLauncher) {
        return m_options.processLauncher(args, env, workDir);
    }
    QProcess proc;
    proc.setProgram(args.first());
    proc.setArguments(args.mid(1));
    proc.setProcessEnvironment(env);
    if (!workDir.isEmpty()) {
        proc.setWorkingDirectory(workDir);
    }
    proc.setChildProcessModifier([]() {
        sigset_t emptyMask;
        sigemptyset(&emptyMask);
        (void)::sigprocmask(SIG_SETMASK, &emptyMask, nullptr);
        std::signal(SIGPIPE, SIG_DFL);
    });
    return proc.startDetached();
}

void SessionManager::enqueueHelper(const QString& program, const QStringList& args, const QProcessEnvironment& env)
{
    if (m_options.processLauncher) {
        (void)m_options.processLauncher(QStringList{program} + args, env, {});
        return;
    }
    m_helperQueue.append(HelperCall{program, args, env});
    startNextHelper();
}

void SessionManager::startNextHelper()
{
    if (m_helperProcess || m_helperQueue.isEmpty()) {
        return;
    }
    m_helperCall = m_helperQueue.takeFirst();
    auto* const proc = new QProcess(this);
    m_helperProcess = proc;
    proc->setProgram(m_helperCall.program);
    proc->setArguments(m_helperCall.args);
    proc->setProcessEnvironment(m_helperCall.env);
    const auto finished = [this, proc]() {
        // A crash gives both signals.
        if (m_helperProcess != proc) {
            return;
        }
        m_helperProcess = nullptr;
        proc->deleteLater();
        // Queued: start() of the next program can fail at once and give its signal here.
        QMetaObject::invokeMethod(this, &SessionManager::startNextHelper, Qt::QueuedConnection);
    };
    QObject::connect(proc, &QProcess::finished, this, finished);
    QObject::connect(proc, &QProcess::errorOccurred, this, finished);
    proc->setChildProcessModifier([]() {
        sigset_t emptyMask;
        sigemptyset(&emptyMask);
        (void)::sigprocmask(SIG_SETMASK, &emptyMask, nullptr);
        std::signal(SIGPIPE, SIG_DFL);
    });
    proc->start();
}

QStringList SessionManager::cancelHelpers()
{
    QList<HelperCall> dropped = std::exchange(m_helperQueue, {});
    if (QProcess* const proc = std::exchange(m_helperProcess, nullptr)) {
        dropped.prepend(m_helperCall);
        proc->disconnect(this);
        proc->kill();
        proc->waitForFinished(1000);
        proc->deleteLater();
    }
    QStringList names;
    for (const HelperCall& call : std::as_const(dropped)) {
        const qsizetype verb = call.args.indexOf(QStringLiteral("unset-environment"));
        if (verb >= 0) {
            names.append(call.args.mid(verb + 1));
        }
    }
    return names;
}

} // namespace Phosphor
