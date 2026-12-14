// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/drm/DrmBackend.h>
#include <backend/drm/KmsHelpers.h>
#include <core/Compositor.h>

#include "presentation-time-server-protocol.h"

#include <sys/epoll.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>

namespace Phosphor {
namespace {

constexpr std::uint32_t kEpollTagSeat = 1;
constexpr std::uint32_t kEpollTagDrm = 2;
constexpr std::uint32_t kEpollTagUdev = 3;
constexpr std::uint32_t kEpollTagLibinput = 4;

} // namespace

DrmBackend::DrmBackend(DrmBackendOptions options)
    : m_options(std::move(options))
    , m_seat(std::move(m_options.seatOps))
    , m_kms(std::move(m_options.kmsOps))
{
}

DrmBackend::~DrmBackend()
{
    if (m_compositor) {
        stop(*m_compositor);
    } else {
        m_libinput.stop();
        m_kms.shutdown();
        if (m_drmDeviceSeatId >= 0) {
            (void)m_seat.closeDevice(m_drmDeviceSeatId);
            m_drmDeviceSeatId = -1;
        }
        if (m_drmFd >= 0) {
            ::close(m_drmFd);
            m_drmFd = -1;
        }
        m_udev.stop();
        if (m_epollFd >= 0) {
            ::close(m_epollFd);
            m_epollFd = -1;
        }
        m_seat.stop();
    }
}

void DrmBackend::registerEpollFd(int fd, std::uint32_t tag)
{
    if (m_epollFd < 0 || fd < 0) {
        return;
    }
    struct epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.u32 = tag;
    (void)::epoll_ctl(m_epollFd, EPOLL_CTL_ADD, fd, &ev);
}

void DrmBackend::unregisterEpollFd(int fd)
{
    if (m_epollFd < 0 || fd < 0) {
        return;
    }
    (void)::epoll_ctl(m_epollFd, EPOLL_CTL_DEL, fd, nullptr);
}

OutputSpec DrmBackend::buildOutputSpec(const KmsConnectorInfo& conn, const KmsOutput& out, std::int32_t posX) const
{
    OutputSpec spec;
    spec.name = conn.name.empty() ? ("DRM-" + std::to_string(conn.connectorId)) : conn.name;
    spec.width = out.currentMode.width > 0 ? out.currentMode.width : 1920;
    spec.height = out.currentMode.height > 0 ? out.currentMode.height : 1080;
    spec.refreshMilliHz = out.currentMode.refreshMilliHz > 0 ? out.currentMode.refreshMilliHz : 60000;
    spec.x = posX;
    spec.y = 0;
    spec.scale = 1.0;
    spec.hasExplicitPosition = true;
    spec.make = conn.make;
    spec.model = conn.model;
    spec.serial = conn.serial;
    spec.physicalWidthMm = conn.physicalWidthMm;
    spec.physicalHeightMm = conn.physicalHeightMm;
    spec.hdrCapable = conn.hdrCapable && conn.hdrSupportsPq && conn.props.hdrOutputMetadata != 0;
    spec.hdrMaxLuminanceNits = conn.hdrMaxLuminanceNits;
    spec.hdrMaxFallNits = conn.hdrMaxFallNits;
    spec.hdrMinLuminanceNits = conn.hdrMinLuminanceNits;
    spec.modes.reserve(conn.modes.size());
    for (const KmsMode& m : conn.modes) {
        spec.modes.push_back(m.toOutputModeInfo());
    }
    return spec;
}

std::int32_t DrmBackend::nextOutputX() const noexcept
{
    if (!m_compositor) {
        return 0;
    }
    std::int64_t maxRight = 0;
    m_compositor->outputs().forEach([&](OutputId, const OutputHot& oh, const OutputCold&) {
        if (oh.enabled) {
            maxRight = std::max<std::int64_t>(maxRight, oh.logicalGeometry.right64());
        }
    });
    return static_cast<std::int32_t>(std::clamp<std::int64_t>(maxRight, INT32_MIN, INT32_MAX));
}

bool DrmBackend::start(Compositor& compositor)
{
    if (m_started) {
        return true;
    }
    m_compositor = &compositor;

    m_epollFd = ::epoll_create1(EPOLL_CLOEXEC);
    if (m_epollFd < 0) {
        m_compositor = nullptr;
        return false;
    }

    const SeatSessionCallbacks seatCbs{
        this,
        &DrmBackend::onSeatEnabled,
        &DrmBackend::onSeatDisabled,
    };
    if (!m_seat.start(seatCbs)) {
        stop(compositor);
        return false;
    }
    // Wait briefly for initial enable_seat on async seatd/logind sessions before opening DRM devices.
    if (!m_seat.waitForActive(2000)) {
        stop(compositor);
        return false;
    }
    registerEpollFd(m_seat.fd(), kEpollTagSeat);

    if (m_options.enableUdev) {
        if (!m_udev.start()) {
            stop(compositor);
            return false;
        }
        registerEpollFd(m_udev.fd(), kEpollTagUdev);
    }

    std::vector<std::string> candidateCards;
    if (!m_options.preferredCardPath.empty()) {
        candidateCards.push_back(m_options.preferredCardPath);
    } else if (m_options.enableUdev) {
        candidateCards = m_udev.findDrmCardPaths(m_seat.seatName());
    }
    if (candidateCards.empty()) {
        candidateCards.emplace_back("/dev/dri/card0");
        candidateCards.emplace_back("/dev/dri/card1");
    }

    for (const std::string& cardPath : candidateCards) {
        int fd = -1;
        const int devId = m_seat.openDevice(cardPath.c_str(), fd);
        if (devId < 0 || fd < 0) {
            if (devId >= 0) {
                (void)m_seat.closeDevice(devId);
            }
            if (fd >= 0) {
                ::close(fd);
            }
            continue;
        }
        if (m_kms.init(fd)) {
            m_drmDeviceSeatId = devId;
            m_drmFd = fd;
            struct stat st{};
            if (::fstat(m_drmFd, &st) == 0) {
                m_drmDeviceId = st.st_rdev;
            }
            break;
        }
        (void)m_seat.closeDevice(devId);
        ::close(fd);
    }

    if (m_drmFd < 0) {
        stop(compositor);
        return false;
    }
    registerEpollFd(m_drmFd, kEpollTagDrm);

    std::int32_t cursorX = 0;
    for (const KmsOutput& out : m_kms.outputs()) {
        const KmsConnectorInfo* const conn = m_kms.findConnector(out.connectorId);
        if (!conn) {
            continue;
        }
        const OutputSpec spec = buildOutputSpec(*conn, out, cursorX);
        const OutputId oid = compositor.addOutput(spec);
        if (oid.isValid()) {
            m_kms.bindOutputId(out.connectorId, oid);
            compositor.syncBackendOutputHdr(oid);
            cursorX += spec.width;
        }
    }

    if (m_options.enableLibinput && m_udev.udevHandle()) {
        const LibinputSessionCallbacks inputCbs{
            this,
            &DrmBackend::onSwitchVtRequested,
            &DrmBackend::onEmergencyQuitRequested,
        };
        if (m_libinput.start(compositor, m_seat, m_udev.udevHandle(), m_seat.seatName(), inputCbs)) {
            m_libinput.applyDeviceConfigs(compositor.input().touchpadConfig(), compositor.input().tabletConfig());
            registerEpollFd(m_libinput.fd(), kEpollTagLibinput);
            (void)m_libinput.dispatch();
        }
    }

    m_started = true;
    (void)compositor.applyStoredOutputConfigForCurrentSet();
    return true;
}

void DrmBackend::stop(Compositor& compositor)
{
    m_started = false;

    unregisterEpollFd(m_libinput.fd());
    m_libinput.stop();

    std::vector<OutputId> toRemove;
    for (const KmsOutput& out : m_kms.outputs()) {
        if (out.outputId.isValid()) {
            toRemove.push_back(out.outputId);
        }
    }

    unregisterEpollFd(m_drmFd);
    m_kms.shutdown();

    if (m_drmDeviceSeatId >= 0) {
        (void)m_seat.closeDevice(m_drmDeviceSeatId);
        m_drmDeviceSeatId = -1;
    }
    if (m_drmFd >= 0) {
        ::close(m_drmFd);
        m_drmFd = -1;
    }
    m_drmDeviceId = 0;

    unregisterEpollFd(m_udev.fd());
    m_udev.stop();

    unregisterEpollFd(m_seat.fd());
    m_seat.stop();

    if (m_epollFd >= 0) {
        ::close(m_epollFd);
        m_epollFd = -1;
    }

    for (const OutputId oid : toRemove) {
        if (compositor.outputs().alive(oid)) {
            (void)compositor.removeOutput(oid);
        }
    }
    m_compositor = nullptr;
}

bool DrmBackend::dispatchEvents()
{
    if (!m_started) {
        return false;
    }

    if (m_epollFd >= 0) {
        struct epoll_event events[16];
        const int n = ::epoll_wait(m_epollFd, events, 16, 0);
        if (n < 0 && errno != EINTR) {
            return false;
        }
        bool needSeat = false;
        bool needDrm = false;
        bool needUdev = false;
        bool needInput = false;
        for (int i = 0; i < n; ++i) {
            switch (events[i].data.u32) {
            case kEpollTagSeat:
                needSeat = true;
                break;
            case kEpollTagDrm:
                needDrm = true;
                break;
            case kEpollTagUdev:
                needUdev = true;
                break;
            case kEpollTagLibinput:
                needInput = true;
                break;
            default:
                break;
            }
        }
        if (needSeat && !m_seat.dispatch(0)) {
            return false;
        }
        if (needDrm && m_kms.isSessionActive()) {
            if (!dispatchPageFlips() && m_kms.isSessionActive()) {
                return false;
            }
        }
        bool hotplugSeen = false;
        if (needUdev) {
            std::vector<DrmUdevEvent> uevents;
            m_udev.drainEvents(uevents);
            for (const DrmUdevEvent& ev : uevents) {
                if (ev.hotplug || ev.action == "change" || ev.action == "add" || ev.action == "remove") {
                    if (ev.devnum == 0 || m_drmDeviceId == 0 || ev.devnum == m_drmDeviceId) {
                        hotplugSeen = true;
                    }
                }
            }
            if (hotplugSeen) {
                (void)handleHotplug();
            }
        }
        if (needInput && !m_libinput.dispatch()) {
            return false;
        }
        if ((needInput || hotplugSeen) && m_compositor) {
            m_compositor->display().flushClients();
        }
        return true;
    }

    return true;
}

bool DrmBackend::dispatchPageFlips()
{
    std::vector<KmsPageFlipEvent> flips;
    if (!m_kms.drainPageFlips(flips)) {
        return false;
    }
    const bool monotonicHwClock = m_kms.hasMonotonicTimestamps();
    for (const KmsPageFlipEvent& ev : flips) {
        ++m_pageFlipsCompleted;
        if (const KmsOutput* const out = m_kms.findOutputByCrtc(ev.crtcId); out && out->outputId.isValid()) {
            if (m_compositor) {
                const std::uint64_t tsNs = monotonicHwClock ? ev.presentTimeNs : 0;
                std::uint32_t flipFlags = static_cast<std::uint32_t>(WP_PRESENTATION_FEEDBACK_KIND_HW_COMPLETION)
                    | (monotonicHwClock ? static_cast<std::uint32_t>(WP_PRESENTATION_FEEDBACK_KIND_HW_CLOCK) : 0u)
                    | (ev.wasDirectScanout ? static_cast<std::uint32_t>(WP_PRESENTATION_FEEDBACK_KIND_ZERO_COPY) : 0u);
                if (!ev.wasAsyncFlip) {
                    flipFlags |= static_cast<std::uint32_t>(WP_PRESENTATION_FEEDBACK_KIND_VSYNC);
                }
                m_compositor->onBackendPageFlipped(out->outputId, tsNs, ev.sequence, flipFlags,
                                                   /*primaryPlaneFlipped=*/!ev.wasCursorOnly);
            }
            if (m_frameReadyCallback) {
                m_frameReadyCallback(m_frameReadyUserData, out->outputId);
            }
        }
    }
    return true;
}

bool DrmBackend::handleHotplug()
{
    if (!m_compositor || !m_kms.isInitialized()) {
        return false;
    }
    // Snapshot OutputIds of connectors before reprobe so removed outputs can be unpublished cleanly.
    std::unordered_map<std::uint32_t, OutputId> oldOutputIds;
    for (const KmsOutput& out : m_kms.outputs()) {
        oldOutputIds[out.connectorId] = out.outputId;
    }

    KmsHotplugResult diff;
    if (!m_kms.reprobeConnectors(diff)) {
        return false;
    }

    for (const std::uint32_t removedConnId : diff.removedConnectors) {
        if (const auto it = oldOutputIds.find(removedConnId); it != oldOutputIds.end() && it->second.isValid()) {
            if (m_compositor->outputs().alive(it->second)) {
                (void)m_compositor->removeOutput(it->second);
            }
        }
    }

    for (const std::uint32_t addedConnId : diff.addedConnectors) {
        const KmsOutput* const out = m_kms.findOutputByConnector(addedConnId);
        const KmsConnectorInfo* const conn = m_kms.findConnector(addedConnId);
        if (!out || !conn) {
            continue;
        }
        const OutputSpec spec = buildOutputSpec(*conn, *out, nextOutputX());
        const OutputId oid = m_compositor->addOutput(spec);
        if (oid.isValid()) {
            m_kms.bindOutputId(addedConnId, oid);
            m_compositor->syncBackendOutputHdr(oid);
            if (m_frameReadyCallback) {
                m_frameReadyCallback(m_frameReadyUserData, oid);
            }
        }
    }

    for (const std::uint32_t reassignedConnId : diff.reassignedConnectors) {
        if (const KmsOutput* const out = m_kms.findOutputByConnector(reassignedConnId);
            out && out->outputId.isValid()) {
            m_compositor->onBackendPageFlipDiscarded(out->outputId);
            m_compositor->invalidateOutputBuffers(out->outputId);
        }
    }

    for (const std::uint32_t changedConnId : diff.modeChangedConnectors) {
        const KmsOutput* const out = m_kms.findOutputByConnector(changedConnId);
        const KmsConnectorInfo* const conn = m_kms.findConnector(changedConnId);
        if (!out || !conn || !out->outputId.isValid()) {
            continue;
        }
        std::vector<OutputModeInfo> updatedModes;
        updatedModes.reserve(conn->modes.size());
        for (const KmsMode& m : conn->modes) {
            updatedModes.push_back(m.toOutputModeInfo());
        }
        (void)m_compositor->setOutputModes(out->outputId, std::move(updatedModes));
        (void)m_compositor->setOutputMode(out->outputId, out->currentMode.width, out->currentMode.height,
                                          out->currentMode.refreshMilliHz);
        m_compositor->invalidateOutputBuffers(out->outputId);
        if (m_frameReadyCallback) {
            m_frameReadyCallback(m_frameReadyUserData, out->outputId);
        }
    }

    if (!diff.addedConnectors.empty() || !diff.removedConnectors.empty()) {
        (void)m_compositor->applyStoredOutputConfigForCurrentSet();
    }
    return true;
}

bool DrmBackend::hasPendingPageFlip(OutputId outputId) const noexcept
{
    const KmsOutput* const out = m_kms.findOutputById(outputId);
    return out && out->flipPending;
}

bool DrmBackend::canPresentOutput(OutputId outputId) const noexcept
{
    if (!m_started || !m_kms.isSessionActive()) {
        return false;
    }
    const KmsOutput* const out = m_kms.findOutputById(outputId);
    return out && out->enabled && out->powerOn && !out->flipPending;
}

std::vector<DrmFormatModifier> DrmBackend::preferredDmabufFormats(OutputId outputId) const
{
    return m_kms.preferredFormats(outputId);
}

bool DrmBackend::isDmabufBufferBusy(OutputId outputId, std::uint64_t bufferKey) const noexcept
{
    return m_kms.isBufferBusy(outputId, bufferKey);
}

void DrmBackend::waitForDmabufRelease(OutputId /*outputId*/, std::uint64_t /*bufferKey*/)
{
}

void DrmBackend::retireDmabufBuffer(OutputId outputId, std::uint64_t bufferKey)
{
    m_kms.retireBuffer(outputId, bufferKey);
}

bool DrmBackend::presentDmabufFrame(OutputId outputId, const DmabufExportInfo& buffer, int renderDoneSyncFd,
                                    const OutputDamageRing::DamageList& damagePx, bool allowAsyncFlip)
{
    return m_kms.presentDmabufFrame(outputId, buffer, renderDoneSyncFd, damagePx, this, allowAsyncFlip);
}

bool DrmBackend::presentShmFrame(OutputId outputId, const std::uint8_t* rgbaPremul, std::int32_t width,
                                 std::int32_t height, std::int32_t strideBytes,
                                 const OutputDamageRing::DamageList& damagePx)
{
    return m_kms.presentShmFrame(outputId, rgbaPremul, width, height, strideBytes, damagePx, this);
}

void DrmBackend::setQuitCallback(void (*fn)(void*), void* userData)
{
    m_quitCallback = fn;
    m_quitUserData = userData;
}

void DrmBackend::setFrameReadyCallback(void (*fn)(void*, OutputId), void* userData)
{
    m_frameReadyCallback = fn;
    m_frameReadyUserData = userData;
}

bool DrmBackend::applyOutputConfiguration(const std::vector<OutputConfigProposal>& proposals, bool commit)
{
    return m_kms.applyOutputConfiguration(proposals, commit);
}

bool DrmBackend::setOutputPowerMode(OutputId outputId, bool powerOn)
{
    return m_kms.setOutputPowerMode(outputId, powerOn);
}

bool DrmBackend::supportsHardwareGamma(OutputId outputId) const noexcept
{
    return m_kms.supportsHardwareGamma(outputId);
}

std::uint32_t DrmBackend::hardwareGammaSize(OutputId outputId) const noexcept
{
    return m_kms.hardwareGammaSize(outputId);
}

bool DrmBackend::setOutputGammaLut(OutputId outputId, std::span<const std::uint16_t> red,
                                   std::span<const std::uint16_t> green, std::span<const std::uint16_t> blue)
{
    return m_kms.setOutputGammaLut(outputId, red, green, blue);
}

bool DrmBackend::usesHardwareCursor(OutputId outputId) const noexcept
{
    const KmsOutput* const out = m_kms.findOutputById(outputId);
    return out && out->hwCursorActive;
}

bool DrmBackend::updateHardwareCursor(OutputId outputId, const SoftwareCursorState& cursor,
                                      const std::uint8_t* rgbaPremul, std::int32_t width, std::int32_t height,
                                      std::int32_t strideBytes, std::uint64_t contentSerial)
{
    if (!m_compositor) {
        return false;
    }
    const OutputHot* const oh = m_compositor->outputs().hot(outputId);
    if (!oh) {
        return false;
    }
    return m_kms.updateHardwareCursor(outputId, oh->logicalGeometry, oh->fractionalScale, oh->transform, cursor,
                                      rgbaPremul, width, height, strideBytes, contentSerial);
}

void DrmBackend::flushHardwareCursor(OutputId outputId)
{
    m_kms.flushPendingCursor(outputId, this);
}

bool DrmBackend::supportsDirectScanout(OutputId outputId) const noexcept
{
    const KmsOutput* const out = m_kms.findOutputById(outputId);
    return m_kms.isInitialized() && m_kms.isSessionActive() && out && out->enabled && out->powerOn
        && out->primaryPlaneId != 0;
}

std::vector<DrmFormatModifier> DrmBackend::scanoutDmabufFormats(OutputId outputId) const
{
    return m_kms.preferredFormats(outputId);
}

bool DrmBackend::testDirectScanout(OutputId outputId, const DirectScanoutBuffer& buffer)
{
    return m_kms.testDirectScanout(outputId, buffer);
}

bool DrmBackend::presentDirectScanout(OutputId outputId, const DirectScanoutBuffer& buffer, int acquireSyncFd,
                                      const OutputDamageRing::DamageList& damagePx, bool allowAsyncFlip)
{
    return m_kms.presentDirectScanout(outputId, buffer, acquireSyncFd, damagePx, this, allowAsyncFlip);
}

void DrmBackend::applyInputDeviceConfig(const TouchpadConfig& touchpad, const TabletConfig& tablet)
{
    m_libinput.applyDeviceConfigs(touchpad, tablet);
}

void DrmBackend::onSeatDisabled(void* userData)
{
    auto* self = static_cast<DrmBackend*>(userData);
    if (!self) {
        return;
    }
    if (self->m_compositor) {
        const std::uint32_t nowMs = static_cast<std::uint32_t>(self->m_compositor->currentMonotonicNs() / 1'000'000ULL);
        self->m_compositor->releaseAllPressedInput(nowMs);
    }
    self->m_libinput.suspend();
    if (self->m_compositor) {
        for (const KmsOutput& out : self->m_kms.outputs()) {
            if (out.flipPending && out.outputId.isValid()) {
                self->m_compositor->onBackendPageFlipDiscarded(out.outputId);
            }
        }
        self->m_compositor->releaseAllDirectScanoutPins();
    }
    self->m_kms.onSessionPaused();
    (void)self->m_seat.acknowledgeDisable();
}

void DrmBackend::onSeatEnabled(void* userData)
{
    auto* self = static_cast<DrmBackend*>(userData);
    if (!self || !self->m_started) {
        return;
    }
    self->m_kms.onSessionResumed();
    (void)self->m_libinput.resume();
    if (self->m_compositor) {
        for (const KmsOutput& out : self->m_kms.outputs()) {
            if (out.outputId.isValid()) {
                self->m_compositor->invalidateOutputBuffers(out.outputId);
                if (self->m_frameReadyCallback) {
                    self->m_frameReadyCallback(self->m_frameReadyUserData, out.outputId);
                }
            }
        }
        self->m_compositor->damageAllOutputs();
    }
}

void DrmBackend::onSwitchVtRequested(void* userData, int vtNumber)
{
    auto* self = static_cast<DrmBackend*>(userData);
    if (self && vtNumber > 0) {
        (void)self->m_seat.switchSession(vtNumber);
    }
}

void DrmBackend::onEmergencyQuitRequested(void* userData)
{
    auto* self = static_cast<DrmBackend*>(userData);
    if (self && self->m_quitCallback) {
        self->m_quitCallback(self->m_quitUserData);
    }
}

} // namespace Phosphor
