// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <gpu/OutputRecorder.h>

#include <QFile>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

namespace Phosphor {

namespace {

/// The longest single wait of the writer. A wait also ends at once when the eventfd fires.
constexpr int kMaxWaitMs = 100;

std::uint64_t monotonicNowNs() noexcept
{
    struct timespec ts{};
    if (::clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000ULL + static_cast<std::uint64_t>(ts.tv_nsec);
}

QString errnoText(int err)
{
    return QString::fromLocal8Bit(std::strerror(err));
}

} // namespace

OutputRecorder::OutputRecorder(QString path, std::int32_t width, std::int32_t height, std::uint64_t periodNs,
                               std::size_t maxQueuedFrames, Clock clock)
    : m_path(std::move(path))
    , m_width(width)
    , m_height(height)
    , m_periodNs(periodNs > 0 ? periodNs : 16'666'667ULL)
    , m_maxQueued(maxQueuedFrames > 0 ? maxQueuedFrames : 1)
    , m_clock(clock ? std::move(clock) : Clock(&monotonicNowNs))
    , m_wakeFd(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK))
{
}

OutputRecorder::~OutputRecorder()
{
    if (m_writer.joinable()) {
        (void)finish(0, std::chrono::milliseconds(0));
    }
    if (m_wakeFd >= 0) {
        ::close(m_wakeFd);
    }
}

void OutputRecorder::start()
{
    if (!m_writer.joinable()) {
        m_writer = std::thread([this]() {
            writerMain();
        });
    }
}

std::uint64_t OutputRecorder::slotOf(std::uint64_t ns) const noexcept
{
    if (!m_firstPresentNs || ns <= *m_firstPresentNs) {
        return 0;
    }
    return (ns - *m_firstPresentNs + m_periodNs / 2) / m_periodNs;
}

void OutputRecorder::wake() noexcept
{
    if (m_wakeFd >= 0) {
        const std::uint64_t one = 1;
        (void)::write(m_wakeFd, &one, sizeof one);
    }
}

void OutputRecorder::pushFrame(QImage image, std::uint64_t presentNs)
{
    if (image.width() != m_width || image.height() != m_height || failed()) {
        return;
    }
    if (image.format() != QImage::Format_RGBA8888_Premultiplied) {
        image = image.convertToFormat(QImage::Format_RGBA8888_Premultiplied);
    }
    {
        std::lock_guard lock(m_mutex);
        if (m_stopping || m_failed.load(std::memory_order_relaxed)) {
            return;
        }
        ++m_stats.framesPresented;
        if (!m_firstPresentNs) {
            m_firstPresentNs = std::max(presentNs, m_streamStartNs);
        }
        if (m_waitsForReader) {
            m_queue.clear();
            m_queue.push_back(Item{std::move(image), 0});
            return;
        }
        // A present time never goes back. An earlier one shares the slot of the last image.
        const std::uint64_t slot = std::max(slotOf(presentNs), m_lastPushedSlot);
        m_lastPushedSlot = slot;
        if (m_queue.size() >= m_maxQueued) {
            // The writer is behind. The image before this one fills its slots.
            ++m_stats.framesDropped;
            return;
        }
        m_queue.push_back(Item{std::move(image), slot});
    }
    wake();
}

bool OutputRecorder::waitsForReader()
{
    std::lock_guard lock(m_mutex);
    return m_waitsForReader;
}

void OutputRecorder::addReadbackTime(std::uint64_t ns) noexcept
{
    std::lock_guard lock(m_mutex);
    ++m_stats.readbacks;
    m_stats.readbackNsTotal += ns;
}

OutputRecorder::Stats OutputRecorder::finish(std::uint64_t endNs, std::chrono::milliseconds deadline)
{
    {
        std::lock_guard lock(m_mutex);
        if (!m_stopping) {
            m_stopping = true;
            m_endNs = endNs;
            m_stopDeadline = std::chrono::steady_clock::now() + deadline;
        }
    }
    wake();
    if (m_writer.joinable()) {
        m_writer.join();
    }
    if (m_fd >= 0) {
        ::close(m_fd);
        m_fd = -1;
    }
    std::lock_guard lock(m_mutex);
    return m_stats;
}

void OutputRecorder::fail(const QString& error)
{
    if (m_fd >= 0) {
        ::close(m_fd);
        m_fd = -1;
    }
    std::lock_guard lock(m_mutex);
    if (m_stats.error.isEmpty()) {
        m_stats.error = error;
    }
    m_queue.clear();
    m_failed.store(true, std::memory_order_release);
}

bool OutputRecorder::pastStopDeadline()
{
    std::lock_guard lock(m_mutex);
    return m_stopping && std::chrono::steady_clock::now() >= m_stopDeadline;
}

void OutputRecorder::waitFor(int fd, short events, int timeoutMs)
{
    {
        std::lock_guard lock(m_mutex);
        if (m_stopping) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(m_stopDeadline
                                                                                    - std::chrono::steady_clock::now());
            timeoutMs = static_cast<int>(std::clamp<std::int64_t>(left.count() + 1, 0, kMaxWaitMs));
        }
    }
    if (timeoutMs < 0 || timeoutMs > kMaxWaitMs) {
        timeoutMs = kMaxWaitMs;
    }
    struct pollfd fds[2] = {{m_wakeFd, POLLIN, 0}, {fd, events, 0}};
    const nfds_t count = fd >= 0 ? 2 : 1;
    if (::poll(fds, count, timeoutMs) > 0 && (fds[0].revents & POLLIN) != 0) {
        std::uint64_t value = 0;
        (void)::read(m_wakeFd, &value, sizeof value);
    }
}

bool OutputRecorder::openOutput()
{
    const QByteArray path = QFile::encodeName(m_path);
    // The fd stays non-blocking, so that a reader that stops reading never holds the writer past the stop deadline.
    // A FIFO answers ENXIO until its reader opens it.
    for (;;) {
        const int fd = ::open(path.constData(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NONBLOCK, 0644);
        if (fd >= 0) {
            m_fd = fd;
            std::lock_guard lock(m_mutex);
            if (m_waitsForReader) {
                // The stream starts now, with the newest image.
                m_waitsForReader = false;
                m_streamStartNs = m_clock();
                if (m_firstPresentNs) {
                    m_firstPresentNs = m_streamStartNs;
                }
            }
            return true;
        }
        const int err = errno;
        if (err == EINTR) {
            continue;
        }
        if (err != ENXIO) {
            fail(QStringLiteral("cannot open %1: %2").arg(m_path, errnoText(err)));
            return false;
        }
        bool stopping = false;
        {
            std::lock_guard lock(m_mutex);
            stopping = m_stopping;
            if (!m_waitsForReader) {
                m_waitsForReader = true;
                if (!m_queue.empty()) {
                    Item newest{std::move(m_queue.back().image), 0};
                    m_queue.clear();
                    m_queue.push_back(std::move(newest));
                }
                m_lastPushedSlot = 0;
            }
        }
        if (stopping) {
            fail(QStringLiteral("no reader opened the FIFO %1").arg(m_path));
            return false;
        }
        waitFor(-1, 0, 20);
    }
}

bool OutputRecorder::writeAll(const char* data, std::size_t size)
{
    while (size > 0) {
        const ssize_t n = ::write(m_fd, data, size);
        if (n > 0) {
            data += n;
            size -= static_cast<std::size_t>(n);
            continue;
        }
        const int err = n < 0 ? errno : EIO;
        if (err == EINTR) {
            continue;
        }
        if (err != EAGAIN) {
            // A FIFO whose reader went away answers EPIPE. Phosphor ignores SIGPIPE.
            fail(QStringLiteral("cannot write %1: %2").arg(m_path, errnoText(err)));
            return false;
        }
        if (pastStopDeadline()) {
            fail(QStringLiteral("the reader of %1 did not take the stream before the stop deadline").arg(m_path));
            return false;
        }
        waitFor(m_fd, POLLOUT, -1);
    }
    return true;
}

bool OutputRecorder::writeFrame(const QImage& image, std::uint64_t count)
{
    const auto* const bits = reinterpret_cast<const char*>(image.constBits());
    const std::size_t rowBytes = static_cast<std::size_t>(m_width) * 4u;
    const std::size_t frameBytes = rowBytes * static_cast<std::size_t>(m_height);
    const bool packed = static_cast<std::size_t>(image.bytesPerLine()) == rowBytes;
    for (std::uint64_t r = 0; r < count; ++r) {
        if (pastStopDeadline()) {
            fail(QStringLiteral("the reader of %1 did not take the stream before the stop deadline").arg(m_path));
            return false;
        }
        if (packed) {
            if (!writeAll(bits, frameBytes)) {
                return false;
            }
        } else {
            for (std::int32_t y = 0; y < m_height; ++y) {
                if (!writeAll(reinterpret_cast<const char*>(image.constScanLine(y)), rowBytes)) {
                    return false;
                }
            }
        }
        std::lock_guard lock(m_mutex);
        ++m_stats.framesWritten;
        m_stats.bytesWritten += frameBytes;
    }
    return true;
}

void OutputRecorder::writerMain()
{
    if (!openOutput()) {
        return;
    }
    // The image that fills slot pendingSlot. It is written once the next image or real time passes the slot.
    QImage pending;
    std::uint64_t pendingSlot = 0;
    bool hasPending = false;
    for (;;) {
        std::optional<Item> item;
        bool stopping = false;
        std::uint64_t endSlot = 0;
        std::optional<std::uint64_t> firstNs;
        {
            std::lock_guard lock(m_mutex);
            if (!m_queue.empty()) {
                item = std::move(m_queue.front());
                m_queue.pop_front();
            }
            stopping = m_stopping;
            endSlot = slotOf(m_endNs);
            firstNs = m_firstPresentNs;
        }
        if (item) {
            if (!hasPending) {
                hasPending = true;
                pendingSlot = item->slot;
            } else if (item->slot > pendingSlot) {
                if (!writeFrame(pending, item->slot - pendingSlot)) {
                    return;
                }
                pendingSlot = item->slot;
            }
            // An image for the slot of the pending one replaces it.
            pending = std::move(item->image);
            continue;
        }
        if (stopping) {
            if (hasPending) {
                // The last image shows until the end, and at least once.
                (void)writeFrame(pending, endSlot > pendingSlot ? endSlot - pendingSlot : 1);
            }
            return;
        }
        if (!hasPending || !firstNs) {
            waitFor(-1, 0, -1);
            continue;
        }
        // No new image: repeat the last one as real time passes, kLiveDelayNs behind it.
        const std::uint64_t dueNs = *firstNs + (pendingSlot + 1) * m_periodNs + kLiveDelayNs;
        const std::uint64_t nowNs = m_clock();
        if (nowNs >= dueNs) {
            if (!writeFrame(pending, 1)) {
                return;
            }
            ++pendingSlot;
            continue;
        }
        waitFor(-1, 0, static_cast<int>((dueNs - nowNs) / 1'000'000ULL) + 1);
    }
}

} // namespace Phosphor
