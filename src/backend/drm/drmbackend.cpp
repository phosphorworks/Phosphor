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
#include <optional>

namespace Phosphor {
namespace {

constexpr std::uint32_t kEpollTagSeat = 1;
constexpr std::uint32_t kEpollTagDrm = 2;
constexpr std::uint32_t kEpollTagUdev = 3;
constexpr std::uint32_t kEpollTagLibinput = 4;
constexpr std::uint32_t kEpollTagSecondaryDrmBase = 100;

[[nodiscard]] std::string cardBaseName(std::string_view path)
{
    const std::size_t slash = path.find_last_of('/');
    if (slash == std::string_view::npos || slash + 1 >= path.size()) {
        return std::string(path);
    }
    return std::string(path.substr(slash + 1));
}

} // namespace

DrmBackend::DrmBackend(DrmBackendOptions options)
    : m_options(std::move(options))
    , m_hasCustomKmsOps(m_options.kmsOps != nullptr)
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
        shutdownSecondaryCards(nullptr);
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

OutputSpec DrmBackend::buildOutputSpec(const KmsConnectorInfo& conn, const KmsOutput& out, std::int32_t posX,
                                       std::string_view cardLabel) const
{
    OutputSpec spec;
    spec.name = conn.name.empty() ? ("DRM-" + std::to_string(conn.connectorId)) : conn.name;
    if (!cardLabel.empty()) {
        spec.name = std::string(cardLabel) + "-" + spec.name;
    }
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
    m_compositor->outputs().forEach([&](OutputId id, const OutputHot& oh, const OutputCold&) {
        // The one that the host keeps on goes off when the new output can stay on.
        if (oh.enabled && id != m_compositor->outputKeptOn()) {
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

    std::string openedPrimaryPath;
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
            openedPrimaryPath = cardPath;
            struct stat st{};
            if (m_options.primaryDrmDeviceIdOverride != 0) {
                m_drmDeviceId = m_options.primaryDrmDeviceIdOverride;
            } else if (::fstat(m_drmFd, &st) == 0) {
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

    auto openSecondaryCard = [&](const std::string& cardPath, dev_t overrideDevId, std::unique_ptr<IKmsOps> ops) {
        int fd = -1;
        const int devId = m_seat.openDevice(cardPath.c_str(), fd);
        if (devId < 0 || fd < 0) {
            if (devId >= 0) {
                (void)m_seat.closeDevice(devId);
            }
            if (fd >= 0) {
                ::close(fd);
            }
            return;
        }
        dev_t resolvedDev = overrideDevId;
        if (resolvedDev == 0) {
            struct stat st{};
            if (::fstat(fd, &st) == 0) {
                resolvedDev = st.st_rdev;
            }
        }
        if (resolvedDev != 0 && resolvedDev == m_drmDeviceId) {
            (void)m_seat.closeDevice(devId);
            ::close(fd);
            return;
        }
        if (resolvedDev != 0) {
            for (const SecondaryGpuCard& existing : m_secondaryCards) {
                if (existing.drmDeviceId == resolvedDev) {
                    (void)m_seat.closeDevice(devId);
                    ::close(fd);
                    return;
                }
            }
        }
        auto secKms = std::make_unique<KmsDevice>(std::move(ops));
        if (!secKms->init(fd)) {
            (void)m_seat.closeDevice(devId);
            ::close(fd);
            return;
        }
        SecondaryGpuCard card;
        card.kms = std::move(secKms);
        card.seatDevId = devId;
        card.drmFd = fd;
        card.drmDeviceId = resolvedDev;
        card.epollTag = m_nextSecondaryEpollTag++;
        card.cardLabel = cardBaseName(cardPath);
        registerEpollFd(card.drmFd, card.epollTag);
        m_secondaryCards.push_back(std::move(card));
    };

    if (!m_options.secondaryCards.empty()) {
        for (SecondaryCardConfig& cfg : m_options.secondaryCards) {
            if (!cfg.cardPath.empty()) {
                openSecondaryCard(cfg.cardPath, cfg.overrideDrmDeviceId, std::move(cfg.kmsOps));
            }
        }
    } else if (m_options.discoverSecondaryCards && !m_hasCustomKmsOps) {
        std::vector<std::string> discoveredCards;
        if (m_options.enableUdev) {
            discoveredCards = m_udev.findDrmCardPaths(m_seat.seatName());
        }
        if (discoveredCards.empty()) {
            discoveredCards = {"/dev/dri/card0", "/dev/dri/card1"};
        }
        for (const std::string& cardPath : discoveredCards) {
            if (cardPath == openedPrimaryPath) {
                continue;
            }
            openSecondaryCard(cardPath, 0, nullptr);
        }
    }

    std::int32_t cursorX = 0;
    auto publishCardOutputs = [&](KmsDevice& kms, std::string_view label) {
        for (const KmsOutput& out : kms.outputs()) {
            const KmsConnectorInfo* const conn = kms.findConnector(out.connectorId);
            if (!conn) {
                continue;
            }
            const OutputSpec spec = buildOutputSpec(*conn, out, cursorX, label);
            const OutputId oid = compositor.addOutput(spec);
            if (oid.isValid()) {
                kms.bindOutputId(out.connectorId, oid);
                compositor.syncBackendOutputHdr(oid);
                cursorX += spec.width;
            }
        }
    };
    publishCardOutputs(m_kms, {});
    for (SecondaryGpuCard& card : m_secondaryCards) {
        if (card.kms) {
            publishCardOutputs(*card.kms, card.cardLabel);
        }
    }

    if (m_options.enableLibinput && m_udev.udevHandle()) {
        const LibinputSessionCallbacks inputCbs{
            this,
            &DrmBackend::onSwitchVtRequested,
            &DrmBackend::onEmergencyQuitRequested,
        };
        if (m_libinput.start(compositor, m_seat, m_udev.udevHandle(), m_seat.seatName(), inputCbs)) {
            m_libinput.applyDeviceConfigs(compositor.input().inputDeviceConfigs());
            registerEpollFd(m_libinput.fd(), kEpollTagLibinput);
            (void)m_libinput.dispatch();
        }
    }

    m_started = true;
    (void)compositor.applyStoredOutputConfigForCurrentSet();
    return true;
}

void DrmBackend::shutdownSecondaryCards(std::vector<OutputId>* outRemovedOutputs)
{
    for (SecondaryGpuCard& card : m_secondaryCards) {
        if (card.kms) {
            if (outRemovedOutputs) {
                for (const KmsOutput& out : card.kms->outputs()) {
                    if (out.outputId.isValid()) {
                        outRemovedOutputs->push_back(out.outputId);
                    }
                }
            }
            unregisterEpollFd(card.drmFd);
            card.kms->shutdown();
            card.kms.reset();
        }
        if (card.seatDevId >= 0) {
            (void)m_seat.closeDevice(card.seatDevId);
            card.seatDevId = -1;
        }
        if (card.drmFd >= 0) {
            ::close(card.drmFd);
            card.drmFd = -1;
        }
        card.drmDeviceId = 0;
    }
    m_secondaryCards.clear();
}

KmsDevice* DrmBackend::kmsForOutput(OutputId outputId, dev_t* outDev, bool* outIsSecondary) noexcept
{
    if (m_kms.findOutputById(outputId) != nullptr) {
        if (outDev) {
            *outDev = m_drmDeviceId;
        }
        if (outIsSecondary) {
            *outIsSecondary = false;
        }
        return &m_kms;
    }
    for (SecondaryGpuCard& card : m_secondaryCards) {
        if (card.kms && card.kms->findOutputById(outputId) != nullptr) {
            if (outDev) {
                *outDev = card.drmDeviceId;
            }
            if (outIsSecondary) {
                *outIsSecondary = true;
            }
            return card.kms.get();
        }
    }
    return nullptr;
}

const KmsDevice* DrmBackend::kmsForOutput(OutputId outputId, dev_t* outDev, bool* outIsSecondary) const noexcept
{
    if (m_kms.findOutputById(outputId) != nullptr) {
        if (outDev) {
            *outDev = m_drmDeviceId;
        }
        if (outIsSecondary) {
            *outIsSecondary = false;
        }
        return &m_kms;
    }
    for (const SecondaryGpuCard& card : m_secondaryCards) {
        if (card.kms && card.kms->findOutputById(outputId) != nullptr) {
            if (outDev) {
                *outDev = card.drmDeviceId;
            }
            if (outIsSecondary) {
                *outIsSecondary = true;
            }
            return card.kms.get();
        }
    }
    return nullptr;
}

dev_t DrmBackend::outputDrmDeviceId(OutputId outputId) const noexcept
{
    dev_t dev = m_drmDeviceId;
    (void)kmsForOutput(outputId, &dev, nullptr);
    return dev;
}

bool DrmBackend::isSecondaryGpuOutput(OutputId outputId) const noexcept
{
    bool isSec = false;
    if (kmsForOutput(outputId, nullptr, &isSec) != nullptr) {
        return isSec;
    }
    return false;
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
    shutdownSecondaryCards(&toRemove);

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
        std::vector<std::uint32_t> firedSecondaryTags;
        bool needUdev = false;
        bool needInput = false;
        for (int i = 0; i < n; ++i) {
            const std::uint32_t tag = events[i].data.u32;
            switch (tag) {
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
                if (tag >= kEpollTagSecondaryDrmBase
                    && std::find(firedSecondaryTags.begin(), firedSecondaryTags.end(), tag)
                        == firedSecondaryTags.end()) {
                    firedSecondaryTags.push_back(tag);
                }
                break;
            }
        }
        if (needSeat && !m_seat.dispatch(0)) {
            return false;
        }
        if (needDrm && m_kms.isSessionActive()) {
            if (!dispatchPageFlipsForKms(m_kms) && m_kms.isSessionActive()) {
                return false;
            }
        }
        bool secondaryDetached = false;
        if (!firedSecondaryTags.empty() && m_kms.isSessionActive()) {
            for (const std::uint32_t tag : firedSecondaryTags) {
                for (std::size_t idx = 0; idx < m_secondaryCards.size(); ++idx) {
                    if (m_secondaryCards[idx].epollTag != tag) {
                        continue;
                    }
                    if (m_secondaryCards[idx].kms && m_secondaryCards[idx].kms->isSessionActive()) {
                        if (!dispatchPageFlipsForKms(*m_secondaryCards[idx].kms) && m_kms.isSessionActive()) {
                            detachSecondaryCard(idx);
                            secondaryDetached = true;
                        }
                    }
                    break;
                }
            }
        }
        bool hotplugSeen = false;
        if (needUdev) {
            std::vector<DrmUdevEvent> uevents;
            m_udev.drainEvents(uevents);
            for (const DrmUdevEvent& ev : uevents) {
                if (ev.hotplug || ev.action == "change" || ev.action == "add" || ev.action == "remove") {
                    bool matchesAnyCard = (ev.devnum == 0 || m_drmDeviceId == 0 || ev.devnum == m_drmDeviceId);
                    if (!matchesAnyCard) {
                        for (const SecondaryGpuCard& card : m_secondaryCards) {
                            if (card.drmDeviceId != 0 && ev.devnum == card.drmDeviceId) {
                                matchesAnyCard = true;
                                break;
                            }
                        }
                    }
                    if (matchesAnyCard) {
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
        if ((needInput || hotplugSeen || secondaryDetached) && m_compositor) {
            m_compositor->display().flushClients();
        }
        return true;
    }

    return true;
}

void DrmBackend::detachSecondaryCard(std::size_t index)
{
    if (index >= m_secondaryCards.size()) {
        return;
    }
    SecondaryGpuCard card = std::move(m_secondaryCards[index]);
    m_secondaryCards.erase(m_secondaryCards.begin() + static_cast<std::ptrdiff_t>(index));

    std::vector<OutputId> removedOutputs;
    if (card.kms) {
        for (const KmsOutput& out : card.kms->outputs()) {
            if (out.outputId.isValid()) {
                removedOutputs.push_back(out.outputId);
            }
        }
        card.kms->shutdown();
        card.kms.reset();
    }
    if (card.drmFd >= 0) {
        unregisterEpollFd(card.drmFd);
    }
    if (card.seatDevId >= 0) {
        (void)m_seat.closeDevice(card.seatDevId);
        card.seatDevId = -1;
    }
    if (card.drmFd >= 0) {
        ::close(card.drmFd);
        card.drmFd = -1;
    }
    if (m_compositor) {
        const OutputChangeScope changes(*m_compositor);
        for (const OutputId oid : removedOutputs) {
            if (m_compositor->outputs().alive(oid)) {
                (void)m_compositor->removeOutput(oid);
            }
        }
        if (!removedOutputs.empty()) {
            (void)m_compositor->applyStoredOutputConfigForCurrentSet();
        }
    }
}

bool DrmBackend::dispatchPageFlipsForKms(KmsDevice& kms)
{
    std::vector<KmsPageFlipEvent> flips;
    if (!kms.drainPageFlips(flips)) {
        return false;
    }
    const bool monotonicHwClock = kms.hasMonotonicTimestamps();
    for (const KmsPageFlipEvent& ev : flips) {
        ++m_pageFlipsCompleted;
        if (const KmsOutput* const out = kms.findOutputByFlip(ev); out && out->outputId.isValid()) {
            const OutputId outputId = out->outputId;
            // A configuration can turn the hardware off before the flip completes. Then no power-off is pending here.
            if (ev.poweredOff || !out->powerOn) {
                if (m_compositor) {
                    m_compositor->onBackendPageFlipDiscarded(outputId);
                    m_compositor->releaseOutputDirectScanoutPins(outputId);
                    m_compositor->onHardwareOutputPoweredOff(outputId);
                }
                continue;
            }
            if (ev.powerOffFailed) {
                if (m_compositor) {
                    m_compositor->syncBackendOutputPowerMode(outputId, true);
                }
            }
            if (m_compositor) {
                const std::uint64_t tsNs = monotonicHwClock ? ev.presentTimeNs : 0;
                std::uint32_t flipFlags = static_cast<std::uint32_t>(WP_PRESENTATION_FEEDBACK_KIND_HW_COMPLETION)
                    | (monotonicHwClock ? static_cast<std::uint32_t>(WP_PRESENTATION_FEEDBACK_KIND_HW_CLOCK) : 0u)
                    | (ev.wasDirectScanout ? static_cast<std::uint32_t>(WP_PRESENTATION_FEEDBACK_KIND_ZERO_COPY) : 0u);
                if (!ev.wasAsyncFlip) {
                    flipFlags |= static_cast<std::uint32_t>(WP_PRESENTATION_FEEDBACK_KIND_VSYNC);
                }
                m_compositor->onBackendPageFlipped(outputId, tsNs, ev.sequence, flipFlags,
                                                   /*primaryPlaneFlipped=*/!ev.wasCursorOnly);
            }
            if (m_frameReadyCallback) {
                m_frameReadyCallback(m_frameReadyUserData, outputId);
            }
        }
    }
    return true;
}

bool DrmBackend::dispatchPageFlips()
{
    const bool primaryOk = dispatchPageFlipsForKms(m_kms);
    for (std::size_t idx = m_secondaryCards.size(); idx-- > 0;) {
        if (m_secondaryCards[idx].kms && m_secondaryCards[idx].kms->isSessionActive()) {
            if (!dispatchPageFlipsForKms(*m_secondaryCards[idx].kms) && m_kms.isSessionActive()) {
                detachSecondaryCard(idx);
            }
        }
    }
    return primaryOk;
}

bool DrmBackend::handleHotplugForKms(KmsDevice& kms, std::string_view cardLabel, bool& outTopologyChanged)
{
    if (!m_compositor || !kms.isInitialized()) {
        return false;
    }
    // Snapshot OutputIds of connectors before reprobe so removed outputs can be unpublished cleanly.
    std::unordered_map<std::uint32_t, OutputId> oldOutputIds;
    for (const KmsOutput& out : kms.outputs()) {
        oldOutputIds[out.connectorId] = out.outputId;
    }

    KmsHotplugResult diff;
    if (!kms.reprobeConnectors(diff)) {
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
        const KmsOutput* const out = kms.findOutputByConnector(addedConnId);
        const KmsConnectorInfo* const conn = kms.findConnector(addedConnId);
        if (!out || !conn) {
            continue;
        }
        const OutputSpec spec = buildOutputSpec(*conn, *out, nextOutputX(), cardLabel);
        const OutputId oid = m_compositor->addOutput(spec, [this, &kms, addedConnId](OutputId id) {
            kms.bindOutputId(addedConnId, id);
            m_compositor->syncBackendOutputHdr(id);
        });
        if (oid.isValid() && m_frameReadyCallback) {
            m_frameReadyCallback(m_frameReadyUserData, oid);
        }
    }

    for (const std::uint32_t reassignedConnId : diff.reassignedConnectors) {
        if (const KmsOutput* const out = kms.findOutputByConnector(reassignedConnId); out && out->outputId.isValid()) {
            const OutputId outputId = out->outputId;
            const bool poweredOn = out->powerOn;
            m_compositor->onBackendPageFlipDiscarded(outputId);
            m_compositor->releaseOutputDirectScanoutPins(outputId);
            m_compositor->invalidateOutputBuffers(outputId);
            if (!poweredOn) {
                m_compositor->onHardwareOutputPoweredOff(outputId);
            } else if (out->enabled && m_frameReadyCallback) {
                // An output that moved to another CRTC is off until its next frame.
                m_frameReadyCallback(m_frameReadyUserData, outputId);
            }
        }
    }

    for (const std::uint32_t resetConnId : diff.powerResetConnectors) {
        if (const KmsOutput* const out = kms.findOutputByConnector(resetConnId); out && out->outputId.isValid()) {
            m_compositor->syncBackendOutputPowerMode(out->outputId, out->powerOn);
            m_compositor->invalidateOutputBuffers(out->outputId);
            const bool alsoModeChanged =
                std::find(diff.modeChangedConnectors.begin(), diff.modeChangedConnectors.end(), resetConnId)
                != diff.modeChangedConnectors.end();
            if (!alsoModeChanged && out->enabled && out->powerOn && m_frameReadyCallback) {
                m_frameReadyCallback(m_frameReadyUserData, out->outputId);
            }
        }
    }

    for (const std::uint32_t changedConnId : diff.modeChangedConnectors) {
        const KmsOutput* const out = kms.findOutputByConnector(changedConnId);
        const KmsConnectorInfo* const conn = kms.findConnector(changedConnId);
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
        if (out->enabled && out->powerOn && m_frameReadyCallback) {
            m_frameReadyCallback(m_frameReadyUserData, out->outputId);
        }
    }

    // The configured mode can be there again, or be gone.
    for (const std::uint32_t connectorId : diff.newModesConnectors) {
        if (const KmsOutput* const out = kms.findOutputByConnector(connectorId); out && out->outputId.isValid()) {
            m_compositor->requestOutputConfiguration(out->outputId);
        }
    }

    if (!diff.addedConnectors.empty() || !diff.removedConnectors.empty() || !diff.newModesConnectors.empty()) {
        outTopologyChanged = true;
    }
    return true;
}

bool DrmBackend::handleHotplug()
{
    // One hotplug can remove an output and add it back (a dock that enumerates again). XWayland
    // hears of the result once, so its scale does not pass through the state between.
    std::optional<OutputChangeScope> changes;
    if (m_compositor) {
        changes.emplace(*m_compositor);
    }
    bool anyTopologyChanged = false;
    bool ok = handleHotplugForKms(m_kms, {}, anyTopologyChanged);
    for (SecondaryGpuCard& card : m_secondaryCards) {
        if (card.kms && card.kms->isInitialized()) {
            ok = handleHotplugForKms(*card.kms, card.cardLabel, anyTopologyChanged) && ok;
        }
    }
    if (anyTopologyChanged && m_compositor) {
        (void)m_compositor->applyStoredOutputConfigForCurrentSet();
    }
    return ok;
}

bool DrmBackend::hasPendingPageFlip(OutputId outputId) const noexcept
{
    const KmsDevice* const kms = kmsForOutput(outputId);
    const KmsOutput* const out = kms ? kms->findOutputById(outputId) : nullptr;
    return out && out->flipPending;
}

bool DrmBackend::canPresentOutput(OutputId outputId) const noexcept
{
    const KmsDevice* const kms = kmsForOutput(outputId);
    if (!m_started || !kms || !kms->isSessionActive()) {
        return false;
    }
    const KmsOutput* const out = kms->findOutputById(outputId);
    return out && out->enabled && out->powerOn && !out->flipPending;
}

std::vector<DrmFormatModifier> DrmBackend::preferredDmabufFormats(OutputId outputId) const
{
    const KmsDevice* const kms = kmsForOutput(outputId);
    return kms ? kms->preferredFormats(outputId) : std::vector<DrmFormatModifier>{};
}

bool DrmBackend::isDmabufBufferBusy(OutputId outputId, std::uint64_t bufferKey) const noexcept
{
    const KmsDevice* const kms = kmsForOutput(outputId);
    return kms && kms->isBufferBusy(outputId, bufferKey);
}

void DrmBackend::waitForDmabufRelease(OutputId /*outputId*/, std::uint64_t /*bufferKey*/)
{
}

void DrmBackend::retireDmabufBuffer(OutputId outputId, std::uint64_t bufferKey)
{
    if (KmsDevice* const kms = kmsForOutput(outputId)) {
        kms->retireBuffer(outputId, bufferKey);
    }
}

bool DrmBackend::presentDmabufFrame(OutputId outputId, const DmabufExportInfo& buffer, int renderDoneSyncFd,
                                    const OutputDamageRing::DamageList& damagePx, bool allowAsyncFlip)
{
    if (KmsDevice* const kms = kmsForOutput(outputId)) {
        const bool shown = kms->presentDmabufFrame(outputId, buffer, renderDoneSyncFd, damagePx, allowAsyncFlip);
        followHdrRefusal(*kms, outputId);
        return shown;
    }
    if (renderDoneSyncFd >= 0) {
        ::close(renderDoneSyncFd);
    }
    return false;
}

bool DrmBackend::presentShmFrame(OutputId outputId, const std::uint8_t* rgbaPremul, std::int32_t width,
                                 std::int32_t height, std::int32_t strideBytes,
                                 const OutputDamageRing::DamageList& damagePx)
{
    KmsDevice* const kms = kmsForOutput(outputId);
    if (!kms) {
        return false;
    }
    const bool shown = kms->presentShmFrame(outputId, rgbaPremul, width, height, strideBytes, damagePx);
    followHdrRefusal(*kms, outputId);
    return shown;
}

void DrmBackend::followHdrRefusal(KmsDevice& kms, OutputId outputId)
{
    if (kms.takeHdrRefusal(outputId) && m_compositor) {
        m_compositor->onBackendHdrRefused(outputId);
    }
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

std::optional<OutputModeInfo> DrmBackend::findOutputMode(OutputId outputId, std::int32_t width, std::int32_t height,
                                                         std::int32_t refreshMilliHz) const
{
    const KmsDevice* const kms = kmsForOutput(outputId);
    const KmsOutput* const out = kms ? kms->findOutputById(outputId) : nullptr;
    const KmsConnectorInfo* const connector = out ? kms->findConnector(out->connectorId) : nullptr;
    const KmsMode* const mode = connector ? findMatchingMode(*connector, width, height, refreshMilliHz) : nullptr;
    return mode ? std::optional(mode->toOutputModeInfo()) : std::nullopt;
}

bool DrmBackend::canConfigureOutputs() const noexcept
{
    return m_kms.isSessionActive();
}

bool DrmBackend::applyOutputConfiguration(const std::vector<OutputConfigProposal>& proposals, bool commit)
{
    if (m_secondaryCards.empty()) {
        return m_kms.applyOutputConfiguration(proposals, commit);
    }
    struct CardConfig
    {
        KmsDevice* kms = nullptr;
        std::vector<OutputConfigProposal> proposals;
        std::vector<KmsDevice::OutputConfig> before;
    };
    std::vector<CardConfig> cards;
    for (const OutputConfigProposal& prop : proposals) {
        KmsDevice* const kms = kmsForOutput(prop.output);
        if (!kms || !kms->findOutputById(prop.output)) {
            return false;
        }
        auto card = std::find_if(cards.begin(), cards.end(), [kms](const CardConfig& c) {
            return c.kms == kms;
        });
        if (card == cards.end()) {
            card = cards.insert(cards.end(), CardConfig{kms, {}, {}});
        }
        card->proposals.push_back(prop);
    }
    // Always validate every touched card first before committing any card.
    for (const CardConfig& card : cards) {
        if (!card.kms->applyOutputConfiguration(card.proposals, /*commit=*/false)) {
            return false;
        }
    }
    if (!commit) {
        return true;
    }
    for (std::size_t i = 0; i < cards.size(); ++i) {
        cards[i].before = cards[i].kms->outputConfigs(cards[i].proposals);
        if (cards[i].kms->applyOutputConfiguration(cards[i].proposals, /*commit=*/true)) {
            continue;
        }
        // The caller keeps the old state, so the cards that changed already go back to it.
        std::optional<OutputChangeScope> changes;
        if (m_compositor) {
            changes.emplace(*m_compositor);
        }
        for (std::size_t done = i; done-- > 0;) {
            const bool restored = cards[done].kms->restoreOutputConfigs(cards[done].before);
            for (const KmsDevice::OutputConfig& config : cards[done].before) {
                syncOutputAfterRollback(*cards[done].kms, config.output, restored);
            }
        }
        return false;
    }
    return true;
}

void DrmBackend::syncOutputAfterRollback(const KmsDevice& kms, OutputId outputId, bool restored)
{
    const KmsOutput* const out = kms.findOutputById(outputId);
    if (!out || !m_compositor) {
        return;
    }
    if (!restored) {
        // The hardware keeps the new state, so the compositor takes it too.
        (void)m_compositor->setOutputEnabled(outputId, out->enabled);
        if (out->enabled) {
            (void)m_compositor->setOutputMode(outputId, out->currentMode.width, out->currentMode.height,
                                              out->currentMode.refreshMilliHz);
        }
    }
    if (out->enabled) {
        if (const OutputHot* const hot = m_compositor->outputs().hot(outputId);
            hot && hot->hdrEnabled && !out->desiredHdrEnabled) {
            m_compositor->syncBackendOutputHdr(outputId); // It went off and on again.
        }
        m_compositor->invalidateOutputBuffers(outputId);
        if (out->powerOn && m_frameReadyCallback) {
            m_frameReadyCallback(m_frameReadyUserData, outputId);
        }
    }
}

bool DrmBackend::supportsHardwareOutputPower(OutputId outputId) const noexcept
{
    const KmsDevice* const kms = kmsForOutput(outputId);
    return kms && kms->isInitialized() && kms->findOutputById(outputId) != nullptr;
}

bool DrmBackend::setOutputPowerMode(OutputId outputId, bool powerOn)
{
    KmsDevice* const kms = kmsForOutput(outputId);
    if (!kms || !kms->setOutputPowerMode(outputId, powerOn)) {
        return false;
    }
    if (powerOn && kms->isSessionActive()) {
        const KmsOutput* const out = kms->findOutputById(outputId);
        if (out && out->enabled && out->powerOn && !out->flipPending && m_frameReadyCallback) {
            m_frameReadyCallback(m_frameReadyUserData, outputId);
        }
    }
    return true;
}

bool DrmBackend::supportsHardwareGamma(OutputId outputId) const noexcept
{
    const KmsDevice* const kms = kmsForOutput(outputId);
    return kms && kms->supportsHardwareGamma(outputId);
}

std::uint32_t DrmBackend::hardwareGammaSize(OutputId outputId) const noexcept
{
    const KmsDevice* const kms = kmsForOutput(outputId);
    return kms ? kms->hardwareGammaSize(outputId) : 0;
}

bool DrmBackend::setOutputGammaLut(OutputId outputId, std::span<const std::uint16_t> red,
                                   std::span<const std::uint16_t> green, std::span<const std::uint16_t> blue)
{
    KmsDevice* const kms = kmsForOutput(outputId);
    return kms && kms->setOutputGammaLut(outputId, red, green, blue);
}

bool DrmBackend::usesHardwareCursor(OutputId outputId) const noexcept
{
    const KmsDevice* const kms = kmsForOutput(outputId);
    const KmsOutput* const out = kms ? kms->findOutputById(outputId) : nullptr;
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
    KmsDevice* const kms = kmsForOutput(outputId);
    if (!oh || !kms) {
        return false;
    }
    return kms->updateHardwareCursor(outputId, oh->logicalGeometry, oh->fractionalScale, oh->transform, cursor,
                                     rgbaPremul, width, height, strideBytes, contentSerial);
}

void DrmBackend::flushHardwareCursor(OutputId outputId)
{
    if (KmsDevice* const kms = kmsForOutput(outputId)) {
        kms->flushPendingCursor(outputId);
    }
}

bool DrmBackend::supportsDirectScanout(OutputId outputId) const noexcept
{
    bool isSecondary = false;
    const KmsDevice* const kms = kmsForOutput(outputId, nullptr, &isSecondary);
    if (!kms || isSecondary) {
        return false;
    }
    const KmsOutput* const out = kms->findOutputById(outputId);
    return kms->isInitialized() && kms->isSessionActive() && out && out->enabled && out->powerOn
        && out->primaryPlaneId != 0;
}

std::vector<DrmFormatModifier> DrmBackend::scanoutDmabufFormats(OutputId outputId) const
{
    const KmsDevice* const kms = kmsForOutput(outputId);
    return kms ? kms->preferredFormats(outputId) : std::vector<DrmFormatModifier>{};
}

bool DrmBackend::testDirectScanout(OutputId outputId, const DirectScanoutBuffer& buffer)
{
    bool isSecondary = false;
    KmsDevice* const kms = kmsForOutput(outputId, nullptr, &isSecondary);
    if (!kms || isSecondary) {
        return false;
    }
    return kms->testDirectScanout(outputId, buffer);
}

bool DrmBackend::presentDirectScanout(OutputId outputId, const DirectScanoutBuffer& buffer, int acquireSyncFd,
                                      const OutputDamageRing::DamageList& damagePx, bool allowAsyncFlip)
{
    bool isSecondary = false;
    KmsDevice* const kms = kmsForOutput(outputId, nullptr, &isSecondary);
    if (!kms || isSecondary) {
        if (acquireSyncFd >= 0) {
            ::close(acquireSyncFd);
        }
        return false;
    }
    return kms->presentDirectScanout(outputId, buffer, acquireSyncFd, damagePx, allowAsyncFlip);
}

bool DrmBackend::supportsVrr(OutputId outputId) const noexcept
{
    const KmsDevice* const kms = kmsForOutput(outputId);
    return kms && kms->supportsVrr(outputId);
}

bool DrmBackend::setOutputAdaptiveSync(OutputId outputId, bool enabled)
{
    KmsDevice* const kms = kmsForOutput(outputId);
    return kms && kms->setOutputAdaptiveSync(outputId, enabled);
}

bool DrmBackend::supportsHdr(OutputId outputId) const noexcept
{
    const KmsDevice* const kms = kmsForOutput(outputId);
    return kms && kms->supportsHdr(outputId);
}

bool DrmBackend::setOutputHdr(OutputId outputId, bool enabled, const ColorImageDescription& description)
{
    KmsDevice* const kms = kmsForOutput(outputId);
    return kms && kms->setOutputHdr(outputId, enabled, description);
}

bool DrmBackend::supportsOverlayPlanes(OutputId outputId) const noexcept
{
    bool isSecondary = false;
    const KmsDevice* const kms = kmsForOutput(outputId, nullptr, &isSecondary);
    return kms && !isSecondary && kms->supportsOverlayPlanes(outputId);
}

std::vector<DrmFormatModifier> DrmBackend::overlayPlaneFormats(OutputId outputId) const
{
    bool isSecondary = false;
    const KmsDevice* const kms = kmsForOutput(outputId, nullptr, &isSecondary);
    return (kms && !isSecondary) ? kms->overlayPlaneFormats(outputId) : std::vector<DrmFormatModifier>{};
}

bool DrmBackend::testOverlayPlane(OutputId outputId, const OverlayPlaneBuffer& buffer)
{
    bool isSecondary = false;
    KmsDevice* const kms = kmsForOutput(outputId, nullptr, &isSecondary);
    return kms && !isSecondary && kms->testOverlayPlane(outputId, buffer);
}

bool DrmBackend::stageOverlayPlane(OutputId outputId, const OverlayPlaneBuffer& buffer, int acquireSyncFd)
{
    bool isSecondary = false;
    KmsDevice* const kms = kmsForOutput(outputId, nullptr, &isSecondary);
    if (!kms || isSecondary) {
        if (acquireSyncFd >= 0) {
            ::close(acquireSyncFd);
        }
        return false;
    }
    return kms->stageOverlayPlane(outputId, buffer, acquireSyncFd);
}

void DrmBackend::clearOverlayPlanes(OutputId outputId)
{
    if (KmsDevice* const kms = kmsForOutput(outputId)) {
        kms->clearOverlayPlanes(outputId);
    }
}

void DrmBackend::applyInputDeviceConfig(const TouchpadConfig& touchpad, const TabletConfig& tablet)
{
    m_libinput.applyDeviceConfigs(touchpad, tablet);
}

void DrmBackend::applyInputDeviceConfig(const InputDeviceConfigs& configs)
{
    m_libinput.applyDeviceConfigs(configs);
}

std::vector<InputDeviceInfo> DrmBackend::listInputDevices() const
{
    return m_libinput.listDevices();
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
        auto discardCardFlips = [&](KmsDevice& kms) {
            for (const KmsOutput& out : kms.outputs()) {
                if (out.flipPending && out.outputId.isValid()) {
                    self->m_compositor->onBackendPageFlipDiscarded(out.outputId);
                }
            }
        };
        discardCardFlips(self->m_kms);
        for (SecondaryGpuCard& card : self->m_secondaryCards) {
            if (card.kms) {
                discardCardFlips(*card.kms);
            }
        }
        self->m_compositor->releaseAllDirectScanoutPins();
    }
    self->m_kms.onSessionPaused();
    for (SecondaryGpuCard& card : self->m_secondaryCards) {
        if (card.kms) {
            card.kms->onSessionPaused();
        }
    }
    if (self->m_compositor) {
        std::vector<OutputId> sleepingOutputs;
        auto collectSleeping = [&](const KmsDevice& kms) {
            for (const KmsOutput& out : kms.outputs()) {
                if (out.outputId.isValid() && !out.powerOn) {
                    sleepingOutputs.push_back(out.outputId);
                }
            }
        };
        collectSleeping(self->m_kms);
        for (const SecondaryGpuCard& card : self->m_secondaryCards) {
            if (card.kms) {
                collectSleeping(*card.kms);
            }
        }
        for (const OutputId outputId : sleepingOutputs) {
            self->m_compositor->onHardwareOutputPoweredOff(outputId);
        }
    }
    (void)self->m_seat.acknowledgeDisable();
}

void DrmBackend::onSeatEnabled(void* userData)
{
    auto* self = static_cast<DrmBackend*>(userData);
    if (!self || !self->m_started) {
        return;
    }
    self->m_kms.onSessionResumed();
    for (SecondaryGpuCard& card : self->m_secondaryCards) {
        if (card.kms) {
            card.kms->onSessionResumed();
        }
    }
    (void)self->m_libinput.resume();
    if (self->m_kms.isHotplugDue() || std::ranges::any_of(self->m_secondaryCards, [](const SecondaryGpuCard& card) {
            return card.kms && card.kms->isHotplugDue();
        })) {
        (void)self->handleHotplug();
    }
    if (self->m_compositor) {
        self->m_compositor->applyDueOutputConfigurations();
    }
    if (self->m_compositor) {
        std::vector<OutputId> activeOutputs;
        std::vector<OutputId> sleepingOutputs;
        auto classifyCardOutputs = [&](const KmsDevice& kms) {
            for (const KmsOutput& out : kms.outputs()) {
                if (!out.outputId.isValid()) {
                    continue;
                }
                if (!out.powerOn) {
                    sleepingOutputs.push_back(out.outputId);
                } else if (out.enabled) {
                    activeOutputs.push_back(out.outputId);
                }
            }
        };
        classifyCardOutputs(self->m_kms);
        for (const SecondaryGpuCard& card : self->m_secondaryCards) {
            if (card.kms) {
                classifyCardOutputs(*card.kms);
            }
        }
        for (const OutputId outputId : sleepingOutputs) {
            self->m_compositor->onHardwareOutputPoweredOff(outputId);
        }
        for (const OutputId outputId : activeOutputs) {
            self->m_compositor->invalidateOutputBuffers(outputId);
            if (self->m_frameReadyCallback) {
                self->m_frameReadyCallback(self->m_frameReadyUserData, outputId);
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
