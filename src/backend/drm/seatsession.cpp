// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/drm/SeatSession.h>

extern "C" {
#include <libseat.h>
}

#include <cerrno>
#include <chrono>

namespace Phosphor {
namespace {

class RealSeatOps final : public ISeatOps
{
public:
    ~RealSeatOps() override
    {
        close();
    }

    bool open(const SeatSessionCallbacks& callbacks) override
    {
        close();
        m_callbacks = callbacks;
        static const struct libseat_seat_listener kListener = {
            .enable_seat = &RealSeatOps::onEnableSeat,
            .disable_seat = &RealSeatOps::onDisableSeat,
        };
        m_seat = libseat_open_seat(&kListener, this);
        if (!m_seat) {
            return false;
        }
        // Pump initial enable_seat event when already active on launch.
        (void)libseat_dispatch(m_seat, 0);
        return true;
    }

    void close() override
    {
        if (m_seat) {
            libseat_close_seat(m_seat);
            m_seat = nullptr;
        }
        m_callbacks = SeatSessionCallbacks{};
    }

    int fd() const noexcept override
    {
        return m_seat ? libseat_get_fd(m_seat) : -1;
    }

    std::string seatName() const override
    {
        if (!m_seat) {
            return {};
        }
        const char* const name = libseat_seat_name(m_seat);
        return name ? std::string(name) : std::string("seat0");
    }

    bool dispatch(int timeoutMs) override
    {
        if (!m_seat) {
            return false;
        }
        while (true) {
            const int rc = libseat_dispatch(m_seat, timeoutMs);
            if (rc < 0) {
                if (errno == EINTR) {
                    continue;
                }
                if (errno == EAGAIN) {
                    return true;
                }
                return false;
            }
            return true;
        }
    }

    int openDevice(const char* path, int& outFd) override
    {
        outFd = -1;
        if (!m_seat || !path) {
            return -1;
        }
        return libseat_open_device(m_seat, path, &outFd);
    }

    bool closeDevice(int deviceId) override
    {
        if (!m_seat || deviceId < 0) {
            return false;
        }
        return libseat_close_device(m_seat, deviceId) == 0;
    }

    bool acknowledgeDisable() override
    {
        if (!m_seat) {
            return false;
        }
        return libseat_disable_seat(m_seat) == 0;
    }

    bool switchSession(int vtNumber) override
    {
        if (!m_seat || vtNumber <= 0) {
            return false;
        }
        return libseat_switch_session(m_seat, vtNumber) == 0;
    }

private:
    static void onEnableSeat(struct libseat* /*seat*/, void* data)
    {
        auto* self = static_cast<RealSeatOps*>(data);
        if (self && self->m_callbacks.onEnableSeat) {
            self->m_callbacks.onEnableSeat(self->m_callbacks.userData);
        }
    }

    static void onDisableSeat(struct libseat* /*seat*/, void* data)
    {
        auto* self = static_cast<RealSeatOps*>(data);
        if (self && self->m_callbacks.onDisableSeat) {
            self->m_callbacks.onDisableSeat(self->m_callbacks.userData);
        }
    }

    struct libseat* m_seat = nullptr;
    SeatSessionCallbacks m_callbacks{};
};

} // namespace

std::unique_ptr<ISeatOps> createRealSeatOps()
{
    return std::make_unique<RealSeatOps>();
}

SeatSession::SeatSession(std::unique_ptr<ISeatOps> ops)
    : m_ops(ops ? std::move(ops) : createRealSeatOps())
{
}

SeatSession::~SeatSession()
{
    stop();
}

bool SeatSession::start(const SeatSessionCallbacks& callbacks)
{
    stop();
    if (!m_ops) {
        return false;
    }
    m_userCallbacks = callbacks;
    SeatSessionCallbacks wrapped{
        this,
        &SeatSession::handleEnableSeat,
        &SeatSession::handleDisableSeat,
    };
    m_open = true;
    if (!m_ops->open(wrapped)) {
        m_open = false;
        m_active = false;
        m_userCallbacks = SeatSessionCallbacks{};
        return false;
    }
    return true;
}

bool SeatSession::waitForActive(int timeoutMs)
{
    if (!m_ops || !m_open) {
        return false;
    }
    if (m_active) {
        return true;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (!m_active) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            break;
        }
        const auto remainingMs =
            static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        const int sliceMs = remainingMs > 50 ? 50 : (remainingMs > 0 ? remainingMs : 1);
        if (!m_ops->dispatch(sliceMs)) {
            return false;
        }
    }
    return m_active;
}

void SeatSession::stop()
{
    if (m_ops && m_open) {
        m_ops->close();
    }
    m_open = false;
    m_active = false;
    m_userCallbacks = SeatSessionCallbacks{};
}

int SeatSession::fd() const noexcept
{
    return (m_ops && m_open) ? m_ops->fd() : -1;
}

std::string SeatSession::seatName() const
{
    return (m_ops && m_open) ? m_ops->seatName() : std::string{};
}

bool SeatSession::dispatch(int timeoutMs)
{
    return m_ops && m_open && m_ops->dispatch(timeoutMs);
}

int SeatSession::openDevice(const char* path, int& outFd)
{
    outFd = -1;
    if (!m_ops || !m_open) {
        return -1;
    }
    return m_ops->openDevice(path, outFd);
}

bool SeatSession::closeDevice(int deviceId)
{
    return m_ops && m_open && m_ops->closeDevice(deviceId);
}

bool SeatSession::switchSession(int vtNumber)
{
    return m_ops && m_open && m_ops->switchSession(vtNumber);
}

bool SeatSession::acknowledgeDisable()
{
    return m_ops && m_open && m_ops->acknowledgeDisable();
}

void SeatSession::handleEnableSeat(void* userData)
{
    auto* self = static_cast<SeatSession*>(userData);
    if (!self) {
        return;
    }
    self->m_active = true;
    if (self->m_userCallbacks.onEnableSeat) {
        self->m_userCallbacks.onEnableSeat(self->m_userCallbacks.userData);
    }
}

void SeatSession::handleDisableSeat(void* userData)
{
    auto* self = static_cast<SeatSession*>(userData);
    if (!self) {
        return;
    }
    self->m_active = false;
    if (self->m_userCallbacks.onDisableSeat) {
        self->m_userCallbacks.onDisableSeat(self->m_userCallbacks.userData);
    }
}

} // namespace Phosphor
