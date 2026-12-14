// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <xwayland/XwaylandServer.h>

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <string>
#include <vector>

extern char** environ;

namespace Phosphor {
namespace {

constexpr const char* kX11SocketDir = "/tmp/.X11-unix";

[[nodiscard]] bool clearCloexec(int fd) noexcept
{
    const int flags = ::fcntl(fd, F_GETFD, 0);
    if (flags < 0) {
        return false;
    }
    return ::fcntl(fd, F_SETFD, flags & ~FD_CLOEXEC) == 0;
}

[[nodiscard]] int bindUnixSocket(const std::string& path, bool isAbstract)
{
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }

    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    socklen_t addrLen = 0;
    if (isAbstract) {
        if (path.size() + 1 >= sizeof(addr.sun_path)) {
            ::close(fd);
            return -1;
        }
        addr.sun_path[0] = '\0';
        std::memcpy(addr.sun_path + 1, path.data(), path.size());
        addrLen = static_cast<socklen_t>(offsetof(struct sockaddr_un, sun_path) + 1 + path.size());
    } else {
        if (path.size() >= sizeof(addr.sun_path)) {
            ::close(fd);
            return -1;
        }
        std::memcpy(addr.sun_path, path.data(), path.size() + 1);
        addrLen = static_cast<socklen_t>(offsetof(struct sockaddr_un, sun_path) + path.size() + 1);
        (void)::unlink(path.c_str());
    }

    if (::bind(fd, reinterpret_cast<const struct sockaddr*>(&addr), addrLen) != 0) {
        ::close(fd);
        return -1;
    }
    if (!isAbstract) {
        (void)::chmod(path.c_str(), 0600);
    }
    if (::listen(fd, 64) != 0) {
        ::close(fd);
        if (!isAbstract) {
            (void)::unlink(path.c_str());
        }
        return -1;
    }
    return fd;
}

[[nodiscard]] bool tryAcquireLockFile(const std::string& lockPath)
{
    for (int attempt = 0; attempt < 2; ++attempt) {
        const int fd = ::open(lockPath.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0444);
        if (fd >= 0) {
            char buf[32]{};
            const int len = std::snprintf(buf, sizeof(buf), "%10d\n", static_cast<int>(::getpid()));
            if (len > 0) {
                (void)::write(fd, buf, static_cast<std::size_t>(len));
            }
            ::close(fd);
            return true;
        }
        if (errno != EEXIST) {
            return false;
        }
        // Check whether the lock file belongs to a dead process.
        const int rfd = ::open(lockPath.c_str(), O_RDONLY | O_CLOEXEC);
        if (rfd < 0) {
            return false;
        }
        char buf[32]{};
        const ssize_t n = ::read(rfd, buf, sizeof(buf) - 1);
        ::close(rfd);
        if (n <= 0) {
            return false;
        }
        buf[n] = '\0';
        char* end = nullptr;
        errno = 0;
        const long pidVal = std::strtol(buf, &end, 10);
        if (end == buf || errno == ERANGE || pidVal <= 0
            || pidVal > static_cast<long>(std::numeric_limits<pid_t>::max())
            || (::kill(static_cast<pid_t>(pidVal), 0) == 0 || errno != ESRCH)) {
            return false;
        }
        // Stale lock file from a terminated process: unlink and retry once.
        if (::unlink(lockPath.c_str()) != 0) {
            return false;
        }
    }
    return false;
}

[[nodiscard]] std::string resolveExecutablePath(const std::string& bin)
{
    if (bin.empty()) {
        return {};
    }
    if (bin.find('/') != std::string::npos) {
        return (::access(bin.c_str(), X_OK) == 0) ? bin : std::string{};
    }
    const char* const pathEnv = std::getenv("PATH");
    if (!pathEnv) {
        return {};
    }
    std::string_view remaining(pathEnv);
    while (!remaining.empty()) {
        const std::size_t sep = remaining.find(':');
        const std::string_view dir = (sep == std::string_view::npos) ? remaining : remaining.substr(0, sep);
        std::string candidate;
        if (dir.empty()) {
            candidate = "./" + bin;
        } else {
            candidate.assign(dir);
            if (candidate.back() != '/') {
                candidate.push_back('/');
            }
            candidate += bin;
        }
        if (::access(candidate.c_str(), X_OK) == 0) {
            return candidate;
        }
        if (sep == std::string_view::npos) {
            break;
        }
        remaining.remove_prefix(sep + 1);
    }
    return {};
}

[[nodiscard]] bool writeAll(int fd, const void* data, std::size_t len) noexcept
{
    const auto* ptr = static_cast<const std::uint8_t*>(data);
    std::size_t written = 0;
    while (written < len) {
        const ssize_t n = ::write(fd, ptr + written, len - written);
        if (n > 0) {
            written += static_cast<std::size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            return false;
        }
    }
    return true;
}

void appendBe16(std::vector<std::uint8_t>& out, std::uint16_t v)
{
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
}

void appendXauthRecord(std::vector<std::uint8_t>& out, std::uint16_t family, std::string_view addr,
                       std::string_view displayNum, std::string_view authName, const std::array<std::uint8_t, 16>& data)
{
    appendBe16(out, family);
    appendBe16(out, static_cast<std::uint16_t>(addr.size()));
    out.insert(out.end(), addr.begin(), addr.end());
    appendBe16(out, static_cast<std::uint16_t>(displayNum.size()));
    out.insert(out.end(), displayNum.begin(), displayNum.end());
    appendBe16(out, static_cast<std::uint16_t>(authName.size()));
    out.insert(out.end(), authName.begin(), authName.end());
    appendBe16(out, static_cast<std::uint16_t>(data.size()));
    out.insert(out.end(), data.begin(), data.end());
}

} // namespace

XwaylandServer::~XwaylandServer()
{
    stop();
}

std::string XwaylandServer::displayName() const
{
    if (m_displayNumber < 0) {
        return {};
    }
    return ":" + std::to_string(m_displayNumber);
}

bool XwaylandServer::createAuthFile()
{
    std::array<std::uint8_t, 16> cookie{};
    std::size_t got = 0;
    while (got < cookie.size()) {
        const ssize_t r = ::getrandom(cookie.data() + got, cookie.size() - got, 0);
        if (r > 0) {
            got += static_cast<std::size_t>(r);
        } else if (r < 0 && errno == EINTR) {
            continue;
        } else {
            const int ufd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
            if (ufd < 0) {
                return false;
            }
            while (got < cookie.size()) {
                const ssize_t nr = ::read(ufd, cookie.data() + got, cookie.size() - got);
                if (nr > 0) {
                    got += static_cast<std::size_t>(nr);
                } else if (nr < 0 && errno == EINTR) {
                    continue;
                } else {
                    ::close(ufd);
                    return false;
                }
            }
            ::close(ufd);
            break;
        }
    }

    std::string dir;
    if (const char* const runtimeDir = std::getenv("XDG_RUNTIME_DIR"); runtimeDir && runtimeDir[0] != '\0') {
        struct stat st{};
        if (::stat(runtimeDir, &st) == 0 && S_ISDIR(st.st_mode) && ::access(runtimeDir, W_OK) == 0) {
            dir = runtimeDir;
        }
    }
    if (dir.empty()) {
        dir = "/tmp";
    }
    std::string tmpl = dir + "/phosphor-xauth-XXXXXX";
    const int fd = ::mkostemp(tmpl.data(), O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    (void)::fchmod(fd, 0600);

    char hostBuf[256]{};
    std::string host;
    if (::gethostname(hostBuf, sizeof(hostBuf) - 1) == 0) {
        hostBuf[sizeof(hostBuf) - 1] = '\0';
        host = hostBuf;
    }
    const std::string dispNum = std::to_string(m_displayNumber);
    constexpr std::string_view kCookieName = "MIT-MAGIC-COOKIE-1";
    constexpr std::uint16_t kFamilyLocal = 256u;
    constexpr std::uint16_t kFamilyWild = 65535u;

    std::vector<std::uint8_t> bytes;
    bytes.reserve(128);
    if (!host.empty()) {
        appendXauthRecord(bytes, kFamilyLocal, host, dispNum, kCookieName, cookie);
    }
    appendXauthRecord(bytes, kFamilyWild, std::string_view{}, dispNum, kCookieName, cookie);

    const bool ok = writeAll(fd, bytes.data(), bytes.size());
    ::close(fd);
    if (!ok) {
        (void)::unlink(tmpl.c_str());
        return false;
    }
    m_authFilePath = std::move(tmpl);
    return true;
}

bool XwaylandServer::acquireDisplaySockets()
{
    (void)::mkdir(kX11SocketDir, 01777);
    const std::int32_t startNum = std::clamp<std::int32_t>(m_options.displayNumberStart, 0, 65000);
    for (std::int32_t n = startNum; n < startNum + 256; ++n) {
        const std::string lockPath = "/tmp/.X" + std::to_string(n) + "-lock";
        const std::string sockPath = std::string(kX11SocketDir) + "/X" + std::to_string(n);
        if (!tryAcquireLockFile(lockPath)) {
            continue;
        }
        const int unixFd = bindUnixSocket(sockPath, /*isAbstract=*/false);
        if (unixFd < 0) {
            (void)::unlink(lockPath.c_str());
            continue;
        }
        int abstractFd = -1;
        if (m_options.enableAbstractSocket) {
            abstractFd = bindUnixSocket(sockPath, /*isAbstract=*/true);
            if (abstractFd < 0) {
                ::close(unixFd);
                (void)::unlink(sockPath.c_str());
                (void)::unlink(lockPath.c_str());
                continue;
            }
        }
        m_displayNumber = n;
        m_lockFilePath = lockPath;
        m_unixSocketPath = sockPath;
        m_unixListenFd = unixFd;
        m_abstractListenFd = abstractFd;
        if (!createAuthFile()) {
            releaseDisplaySockets();
            return false;
        }
        return true;
    }
    return false;
}

void XwaylandServer::releaseDisplaySockets()
{
    if (m_unixListenFd >= 0) {
        ::close(m_unixListenFd);
        m_unixListenFd = -1;
    }
    if (m_abstractListenFd >= 0) {
        ::close(m_abstractListenFd);
        m_abstractListenFd = -1;
    }
    if (!m_unixSocketPath.empty()) {
        (void)::unlink(m_unixSocketPath.c_str());
        m_unixSocketPath.clear();
    }
    if (!m_lockFilePath.empty()) {
        (void)::unlink(m_lockFilePath.c_str());
        m_lockFilePath.clear();
    }
    if (!m_authFilePath.empty()) {
        (void)::unlink(m_authFilePath.c_str());
        m_authFilePath.clear();
    }
    m_displayNumber = -1;
}

void XwaylandServer::installSignalSources()
{
    if (!m_display) {
        return;
    }
    wl_event_loop* const loop = wl_display_get_event_loop(m_display);
    if (!loop) {
        return;
    }
    if (!m_sigUsr1Source) {
        m_sigUsr1Source = wl_event_loop_add_signal(loop, SIGUSR1, &XwaylandServer::onSigUsr1, this);
    }
    if (!m_sigChldSource) {
        m_sigChldSource = wl_event_loop_add_signal(loop, SIGCHLD, &XwaylandServer::onSigChld, this);
    }
}

void XwaylandServer::removeSignalSources()
{
    if (m_sigUsr1Source) {
        wl_event_source_remove(m_sigUsr1Source);
        m_sigUsr1Source = nullptr;
    }
    if (m_sigChldSource) {
        wl_event_source_remove(m_sigChldSource);
        m_sigChldSource = nullptr;
    }
}

void XwaylandServer::cancelRestartTimer()
{
    if (m_restartTimer) {
        wl_event_source_remove(m_restartTimer);
        m_restartTimer = nullptr;
    }
}

void XwaylandServer::onWaylandClientDestroyed(wl_listener* listener, void* /*data*/)
{
    auto* node =
        reinterpret_cast<ClientDestroyNode*>(reinterpret_cast<char*>(listener) - offsetof(ClientDestroyNode, listener));
    if (node && node->owner) {
        node->owner->m_waylandClient = nullptr;
        node->owner->m_clientDestroyHooked = false;
        if (node->owner->m_callbacks.onClientCreated) {
            node->owner->m_callbacks.onClientCreated(node->owner->m_callbacks.userData, nullptr);
        }
    }
}

void XwaylandServer::teardownProcess(bool terminateChild)
{
    if (m_wmFd >= 0) {
        ::close(m_wmFd);
        m_wmFd = -1;
    }
    if (m_clientDestroyHooked) {
        wl_list_remove(&m_clientDestroyNode.listener.link);
        m_clientDestroyHooked = false;
    }
    if (m_waylandClient) {
        wl_client* const client = m_waylandClient;
        m_waylandClient = nullptr;
        wl_client_destroy(client);
    }
    if (m_pid > 0) {
        if (terminateChild) {
            (void)::kill(m_pid, SIGTERM);
            int status = 0;
            bool reaped = false;
            for (int i = 0; i < 40; ++i) {
                const pid_t r = ::waitpid(m_pid, &status, WNOHANG);
                if (r == m_pid || (r < 0 && errno == ECHILD)) {
                    reaped = true;
                    break;
                }
                ::usleep(10'000);
            }
            if (!reaped) {
                (void)::kill(m_pid, SIGKILL);
                (void)::waitpid(m_pid, &status, 0);
            }
        }
        m_pid = -1;
    }
}

bool XwaylandServer::spawnProcess()
{
    if (!m_display || m_displayNumber < 0 || m_unixListenFd < 0) {
        return false;
    }
    teardownProcess(/*terminateChild=*/true);

    const std::string bin = m_options.xwaylandBinary.empty() ? std::string("Xwayland") : m_options.xwaylandBinary;
    const std::string resolvedBin = resolveExecutablePath(bin);
    if (resolvedBin.empty()) {
        return false;
    }

    int wlPair[2] = {-1, -1};
    int wmPair[2] = {-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, wlPair) != 0) {
        return false;
    }
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, wmPair) != 0) {
        ::close(wlPair[0]);
        ::close(wlPair[1]);
        return false;
    }

    m_waylandClient = wl_client_create(m_display, wlPair[0]);
    if (!m_waylandClient) {
        ::close(wlPair[0]);
        ::close(wlPair[1]);
        ::close(wmPair[0]);
        ::close(wmPair[1]);
        return false;
    }
    m_clientDestroyNode.owner = this;
    m_clientDestroyNode.listener.notify = &XwaylandServer::onWaylandClientDestroyed;
    wl_client_add_destroy_listener(m_waylandClient, &m_clientDestroyNode.listener);
    m_clientDestroyHooked = true;

    // Pre-build argv and filtered envp BEFORE fork() so the child calls only
    // async-signal-safe POSIX functions in a multithreaded process.
    const std::string dispArg = ":" + std::to_string(m_displayNumber);
    const std::string wlFdStr = std::to_string(wlPair[1]);
    const std::string wmFdStr = std::to_string(wmPair[1]);
    const std::string unixFdStr = std::to_string(m_unixListenFd);
    const std::string abstractFdStr = (m_abstractListenFd >= 0) ? std::to_string(m_abstractListenFd) : std::string{};

    std::vector<char*> argv;
    argv.reserve(14);
    argv.push_back(const_cast<char*>(resolvedBin.c_str()));
    argv.push_back(const_cast<char*>(dispArg.c_str()));
    argv.push_back(const_cast<char*>("-rootless"));
    argv.push_back(const_cast<char*>("-noreset"));
    if (!m_authFilePath.empty()) {
        argv.push_back(const_cast<char*>("-auth"));
        argv.push_back(const_cast<char*>(m_authFilePath.c_str()));
    }
    argv.push_back(const_cast<char*>("-listenfd"));
    argv.push_back(const_cast<char*>(unixFdStr.c_str()));
    if (!abstractFdStr.empty()) {
        argv.push_back(const_cast<char*>("-listenfd"));
        argv.push_back(const_cast<char*>(abstractFdStr.c_str()));
    }
    argv.push_back(const_cast<char*>("-wm"));
    argv.push_back(const_cast<char*>(wmFdStr.c_str()));
    argv.push_back(nullptr);

    std::vector<std::string> envStorage;
    if (environ) {
        for (char** ep = environ; *ep != nullptr; ++ep) {
            const std::string_view entry(*ep);
            if (entry.starts_with("WAYLAND_SOCKET=") || entry.starts_with("WAYLAND_DISPLAY=")
                || entry.starts_with("DISPLAY=")) {
                continue;
            }
            envStorage.emplace_back(entry);
        }
    }
    envStorage.push_back("WAYLAND_SOCKET=" + wlFdStr);
    std::vector<char*> envp;
    envp.reserve(envStorage.size() + 1);
    for (std::string& e : envStorage) {
        envp.push_back(e.data());
    }
    envp.push_back(nullptr);

    const pid_t child = ::fork();
    if (child < 0) {
        ::close(wlPair[1]);
        ::close(wmPair[0]);
        ::close(wmPair[1]);
        teardownProcess(/*terminateChild=*/false);
        return false;
    }

    if (child == 0) {
        // Child process: async-signal-safe calls only.
        sigset_t emptyMask;
        sigemptyset(&emptyMask);
        (void)sigprocmask(SIG_SETMASK, &emptyMask, nullptr);
        struct sigaction ign{};
        ign.sa_handler = SIG_IGN;
        sigemptyset(&ign.sa_mask);
        (void)::sigaction(SIGUSR1, &ign, nullptr);

        if (!clearCloexec(wlPair[1]) || !clearCloexec(wmPair[1]) || !clearCloexec(m_unixListenFd)
            || (m_abstractListenFd >= 0 && !clearCloexec(m_abstractListenFd))) {
            ::_exit(126);
        }

        ::execve(resolvedBin.c_str(), argv.data(), envp.data());
        ::_exit(127);
    }

    // Parent closes the child ends of the socketpairs and exposes the client.
    ::close(wlPair[1]);
    ::close(wmPair[1]);
    m_pid = child;
    m_wmFd = wmPair[0];
    m_state = XwaylandState::Starting;
    if (m_callbacks.onClientCreated) {
        m_callbacks.onClientCreated(m_callbacks.userData, m_waylandClient);
    }
    return true;
}

bool XwaylandServer::start(wl_display* display, const XwaylandOptions& options,
                           const XwaylandServerCallbacks& callbacks)
{
    stop();
    if (!display) {
        return false;
    }
    m_display = display;
    m_options = options;
    m_callbacks = callbacks;
    m_crashCount = 0;
    m_restartCount = 0;
    m_stopping = false;

    if (!acquireDisplaySockets()) {
        m_state = XwaylandState::Failed;
        return false;
    }
    installSignalSources();
    if (!spawnProcess()) {
        stop();
        m_state = XwaylandState::Failed;
        return false;
    }
    return true;
}

void XwaylandServer::stop()
{
    m_stopping = true;
    cancelRestartTimer();
    removeSignalSources();
    teardownProcess(/*terminateChild=*/true);
    releaseDisplaySockets();
    m_state = XwaylandState::Stopped;
    m_display = nullptr;
    m_callbacks = XwaylandServerCallbacks{};
    m_stopping = false;
}

int XwaylandServer::onSigUsr1(int /*signalNumber*/, void* data)
{
    auto* self = static_cast<XwaylandServer*>(data);
    if (!self || self->m_stopping || self->m_state != XwaylandState::Starting || self->m_wmFd < 0) {
        return 0;
    }
    self->m_state = XwaylandState::Ready;
    const int wmFd = self->m_wmFd;
    self->m_wmFd = -1;
    if (self->m_callbacks.onReady) {
        self->m_callbacks.onReady(self->m_callbacks.userData, wmFd, self->m_displayNumber);
    } else {
        ::close(wmFd);
    }
    return 0;
}

int XwaylandServer::onSigChld(int /*signalNumber*/, void* data)
{
    auto* self = static_cast<XwaylandServer*>(data);
    if (!self || self->m_stopping || self->m_pid <= 0) {
        return 0;
    }
    int status = 0;
    const pid_t r = ::waitpid(self->m_pid, &status, WNOHANG);
    if (r == self->m_pid) {
        self->m_pid = -1;
        self->handleChildExit(status);
    }
    return 0;
}

void XwaylandServer::handleChildExit(int /*waitStatus*/)
{
    if (m_stopping) {
        return;
    }
    teardownProcess(/*terminateChild=*/false);
    ++m_crashCount;

    const bool canRestart =
        (m_restartCount < m_options.maxCrashRestarts) && (m_display != nullptr) && (m_unixListenFd >= 0);
    if (canRestart) {
        ++m_restartCount;
        m_state = XwaylandState::RestartBackoff;
        if (m_callbacks.onExited) {
            m_callbacks.onExited(m_callbacks.userData, /*willRestart=*/true, m_restartCount);
        }
        cancelRestartTimer();
        wl_event_loop* const loop = wl_display_get_event_loop(m_display);
        if (loop) {
            const std::uint32_t delayMs = computeXwaylandBackoffMs(m_options.initialBackoffMs, m_restartCount);
            m_restartTimer = wl_event_loop_add_timer(loop, &XwaylandServer::onRestartTimer, this);
            if (m_restartTimer) {
                wl_event_source_timer_update(m_restartTimer, static_cast<int>(delayMs));
            }
        }
    } else {
        m_state = XwaylandState::Failed;
        releaseDisplaySockets();
        if (m_callbacks.onExited) {
            m_callbacks.onExited(m_callbacks.userData, /*willRestart=*/false, m_restartCount);
        }
    }
}

int XwaylandServer::onRestartTimer(void* data)
{
    auto* self = static_cast<XwaylandServer*>(data);
    if (!self || self->m_stopping || self->m_state != XwaylandState::RestartBackoff) {
        return 0;
    }
    self->cancelRestartTimer();
    if (!self->spawnProcess()) {
        self->m_state = XwaylandState::Failed;
        self->releaseDisplaySockets();
        if (self->m_callbacks.onExited) {
            self->m_callbacks.onExited(self->m_callbacks.userData, /*willRestart=*/false, self->m_restartCount);
        }
    }
    return 0;
}

} // namespace Phosphor
