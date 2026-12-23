// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QImage>
#include <QString>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>

namespace Phosphor {

/**
 * @brief Writes the frames of one output as a raw constant-frame-rate video stream (test mode only).
 *
 * The stream is tightly packed RGBA8888 frames (premultiplied alpha, top row first) with no header, one frame for
 * each refresh period of the output. The periods form a grid from the first frame's present time. Each image fills
 * the slots from its own slot until the slot of the next image, so the stream keeps the real duration. When no new
 * image comes, the writer repeats the last one as real time passes, a short delay (kLiveDelayNs) behind it, because a
 * read-back arrives about one frame after its present.
 *
 * A writer thread writes to a file or a FIFO, so the render thread only queues an implicitly shared image. When
 * maxQueuedFrames images wait, the recorder drops the new image and counts it. The image before it then fills its
 * slots. While a FIFO has no reader, the recorder keeps only the newest image, and the grid starts when the reader
 * opens the FIFO. So a reader that starts late gets no backlog. The writer never blocks the caller: finish() gives a
 * slow reader a deadline and then ends the stream with an error.
 */
class OutputRecorder
{
public:
    /// A monotonic clock in the time base of the present times (CLOCK_MONOTONIC by default).
    using Clock = std::function<std::uint64_t()>;

    /// How far behind real time the writer repeats the last image while no new image comes.
    static constexpr std::uint64_t kLiveDelayNs = 200'000'000;

    struct Stats
    {
        /// Images that pushFrame() took, dropped ones and those before the reader opened the FIFO included
        std::uint64_t framesPresented = 0;
        std::uint64_t framesWritten = 0; ///< Frames in the stream, repeats included
        std::uint64_t framesDropped = 0; ///< Images that a full queue dropped
        std::uint64_t bytesWritten = 0;
        std::uint64_t readbacks = 0; ///< Read-backs that addReadbackTime() counted
        std::uint64_t readbackNsTotal = 0; ///< Render-thread time of those read-backs
        QString error; ///< The first error, empty when none
    };

    /// @p periodNs is the refresh period of the output. @p maxQueuedFrames bounds the images that wait for the writer.
    OutputRecorder(QString path, std::int32_t width, std::int32_t height, std::uint64_t periodNs,
                   std::size_t maxQueuedFrames = 8, Clock clock = {});
    ~OutputRecorder();

    OutputRecorder(const OutputRecorder&) = delete;
    OutputRecorder& operator=(const OutputRecorder&) = delete;

    /// Start the writer thread. The thread opens the path. A FIFO opens when its reader opens it.
    void start();

    /// Queue the image that the output presents from @p presentNs on. An image of another size is ignored.
    void pushFrame(QImage image, std::uint64_t presentNs);

    /// True while the path is a FIFO with no reader. The stream starts when the reader opens it.
    [[nodiscard]] bool waitsForReader();

    /// Count one read-back of @p ns render-thread time.
    void addReadbackTime(std::uint64_t ns) noexcept;

    /// True once the stream ended with an error. Further frames are ignored.
    [[nodiscard]] bool failed() const noexcept
    {
        return m_failed.load(std::memory_order_acquire);
    }

    /// Show the last image until @p endNs, write what waits, close the stream and return the totals. When the reader
    /// takes longer than @p deadline, the writer stops with an error.
    Stats finish(std::uint64_t endNs, std::chrono::milliseconds deadline = std::chrono::milliseconds(2000));

    [[nodiscard]] std::int32_t width() const noexcept
    {
        return m_width;
    }
    [[nodiscard]] std::int32_t height() const noexcept
    {
        return m_height;
    }
    [[nodiscard]] std::uint64_t periodNs() const noexcept
    {
        return m_periodNs;
    }

private:
    struct Item
    {
        QImage image;
        std::uint64_t slot = 0;
    };

    [[nodiscard]] std::uint64_t slotOf(std::uint64_t ns) const noexcept;
    void writerMain();
    [[nodiscard]] bool openOutput();
    /// Write @p image @p count times. False after an error, which fail() recorded.
    [[nodiscard]] bool writeFrame(const QImage& image, std::uint64_t count);
    [[nodiscard]] bool writeAll(const char* data, std::size_t size);
    /// Wait until the eventfd fires, @p fd is ready for @p events, or @p timeoutMs passes (-1: no limit).
    void waitFor(int fd, short events, int timeoutMs);
    [[nodiscard]] bool pastStopDeadline();
    void wake() noexcept;
    /// End the stream with @p error: close it and drop every queued frame.
    void fail(const QString& error);

    const QString m_path;
    const std::int32_t m_width;
    const std::int32_t m_height;
    const std::uint64_t m_periodNs;
    const std::size_t m_maxQueued;
    const Clock m_clock;

    std::mutex m_mutex;
    std::deque<Item> m_queue; ///< Guarded by m_mutex
    std::optional<std::uint64_t> m_firstPresentNs; ///< Guarded by m_mutex
    std::uint64_t m_lastPushedSlot = 0; ///< Guarded by m_mutex
    bool m_stopping = false; ///< Guarded by m_mutex
    std::uint64_t m_endNs = 0; ///< Guarded by m_mutex, set with m_stopping
    bool m_waitsForReader = false; ///< Guarded by m_mutex. The FIFO has no reader yet
    std::uint64_t m_streamStartNs = 0; ///< Guarded by m_mutex. The time when a late reader opened the FIFO, or 0
    std::chrono::steady_clock::time_point m_stopDeadline; ///< Guarded by m_mutex, set with m_stopping
    Stats m_stats; ///< Guarded by m_mutex
    std::atomic<bool> m_failed{false};
    int m_wakeFd = -1; ///< eventfd that wakes the writer
    int m_fd = -1; ///< Writer thread only
    std::thread m_writer;
};

} // namespace Phosphor
