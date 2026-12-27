// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <backend/IBackend.h>
#include <backend/drm/KmsDevice.h>
#include <backend/drm/LibinputManager.h>
#include <backend/drm/SeatSession.h>
#include <backend/drm/UdevMonitor.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <sys/types.h>
#include <vector>

namespace Phosphor {

/// Configuration for one secondary DRM/KMS GPU card.
struct SecondaryCardConfig
{
    std::string cardPath;
    dev_t overrideDrmDeviceId = 0; ///< Optional explicit st_rdev for mock multi-GPU tests
    std::unique_ptr<IKmsOps> kmsOps;
};

/// Configuration and optional test seams for DrmBackend.
struct DrmBackendOptions
{
    std::string preferredCardPath;
    dev_t primaryDrmDeviceIdOverride = 0; ///< Optional explicit st_rdev for mock multi-GPU tests
    bool enableUdev = true;
    bool enableLibinput = true;
    bool discoverSecondaryCards = true;
    std::unique_ptr<ISeatOps> seatOps;
    std::unique_ptr<IKmsOps> kmsOps;
    std::vector<SecondaryCardConfig> secondaryCards;
};

/**
 * @brief Native Linux DRM/KMS + libseat + libinput + udev backend
 *        (workspace#6 Phase 8, workspace#32 section 2).
 *
 * Qt-free backend implementing IBackend:
 *   - Opens KMS and evdev device fds through libseat (no root privileges).
 *   - Multiplexes libseat, DRM page-flip, udev hotplug, and libinput fds into
 *     one epoll descriptor returned by eventFd().
 *   - Drives atomic KMS modesetting, hardware GAMMA_LUT, hardware cursor plane
 *     with automatic software fallback, multi-output zwlr_output_manager_v1
 *     atomic test/commit, VT switch pause/resume, and link-status BAD recovery.
 */
class DrmBackend final : public IBackend
{
public:
    explicit DrmBackend(DrmBackendOptions options = {});
    ~DrmBackend() override;

    [[nodiscard]] std::string_view name() const noexcept override
    {
        return "drm";
    }

    [[nodiscard]] bool start(Compositor& compositor) override;
    void stop(Compositor& compositor) override;

    [[nodiscard]] int eventFd() const noexcept override
    {
        return m_epollFd;
    }

    bool dispatchEvents() override;

    [[nodiscard]] dev_t drmDeviceId() const noexcept override
    {
        return m_drmDeviceId;
    }

    [[nodiscard]] dev_t outputDrmDeviceId(OutputId outputId) const noexcept override;
    [[nodiscard]] bool isSecondaryGpuOutput(OutputId outputId) const noexcept override;

    [[nodiscard]] bool deliversAsyncPresentation() const noexcept override
    {
        return true;
    }

    [[nodiscard]] bool hasPendingPageFlip(OutputId outputId) const noexcept override;

    [[nodiscard]] bool canPresentOutput(OutputId outputId) const noexcept override;
    [[nodiscard]] bool supportsDmabufPresent() const noexcept override
    {
        return true;
    }

    [[nodiscard]] std::vector<DrmFormatModifier> preferredDmabufFormats(OutputId outputId) const override;
    [[nodiscard]] bool isDmabufBufferBusy(OutputId outputId, std::uint64_t bufferKey) const noexcept override;
    void waitForDmabufRelease(OutputId outputId, std::uint64_t bufferKey) override;
    void retireDmabufBuffer(OutputId outputId, std::uint64_t bufferKey) override;
    bool presentDmabufFrame(OutputId outputId, const DmabufExportInfo& buffer, int renderDoneSyncFd,
                            const OutputDamageRing::DamageList& damagePx, bool allowAsyncFlip = false) override;

    [[nodiscard]] bool needsReadbackPresent() const noexcept override
    {
        return false;
    }

    bool presentShmFrame(OutputId outputId, const std::uint8_t* rgbaPremul, std::int32_t width, std::int32_t height,
                         std::int32_t strideBytes, const OutputDamageRing::DamageList& damagePx) override;

    void setQuitCallback(void (*fn)(void*), void* userData) override;
    void setFrameReadyCallback(void (*fn)(void*, OutputId), void* userData) override;

    [[nodiscard]] std::optional<OutputModeInfo> findOutputMode(OutputId outputId, std::int32_t width,
                                                               std::int32_t height,
                                                               std::int32_t refreshMilliHz) const override;
    [[nodiscard]] bool canConfigureOutputs() const noexcept override;
    [[nodiscard]] bool applyOutputConfiguration(const std::vector<OutputConfigProposal>& proposals,
                                                bool commit) override;
    [[nodiscard]] bool supportsHardwareOutputPower(OutputId outputId) const noexcept override;
    bool setOutputPowerMode(OutputId outputId, bool powerOn) override;
    [[nodiscard]] bool supportsHardwareGamma(OutputId outputId) const noexcept override;
    [[nodiscard]] std::uint32_t hardwareGammaSize(OutputId outputId) const noexcept override;
    bool setOutputGammaLut(OutputId outputId, std::span<const std::uint16_t> red, std::span<const std::uint16_t> green,
                           std::span<const std::uint16_t> blue) override;
    [[nodiscard]] bool supportsHardwareCursor() const noexcept override
    {
        return true;
    }

    void hardwareCursorLimits(std::uint32_t& outMaxWidth, std::uint32_t& outMaxHeight) const noexcept override
    {
        outMaxWidth = m_kms.cursorWidth();
        outMaxHeight = m_kms.cursorHeight();
    }

    [[nodiscard]] bool usesHardwareCursor(OutputId outputId) const noexcept override;
    bool updateHardwareCursor(OutputId outputId, const SoftwareCursorState& cursor, const std::uint8_t* rgbaPremul,
                              std::int32_t width, std::int32_t height, std::int32_t strideBytes,
                              std::uint64_t contentSerial) override;
    void flushHardwareCursor(OutputId outputId) override;

    [[nodiscard]] bool supportsDirectScanout(OutputId outputId) const noexcept override;
    [[nodiscard]] std::vector<DrmFormatModifier> scanoutDmabufFormats(OutputId outputId) const override;
    [[nodiscard]] bool testDirectScanout(OutputId outputId, const DirectScanoutBuffer& buffer) override;
    bool presentDirectScanout(OutputId outputId, const DirectScanoutBuffer& buffer, int acquireSyncFd,
                              const OutputDamageRing::DamageList& damagePx, bool allowAsyncFlip = false) override;
    [[nodiscard]] bool supportsAsyncPageFlip() const noexcept override
    {
        return m_kms.supportsAsyncPageFlip();
    }
    [[nodiscard]] bool supportsVrr(OutputId outputId) const noexcept override;
    bool setOutputAdaptiveSync(OutputId outputId, bool enabled) override;
    [[nodiscard]] bool supportsHdr(OutputId outputId) const noexcept override;
    bool setOutputHdr(OutputId outputId, bool enabled, const ColorImageDescription& description) override;
    [[nodiscard]] bool supportsOverlayPlanes(OutputId outputId) const noexcept override;
    [[nodiscard]] std::vector<DrmFormatModifier> overlayPlaneFormats(OutputId outputId) const override;
    [[nodiscard]] bool testOverlayPlane(OutputId outputId, const OverlayPlaneBuffer& buffer) override;
    bool stageOverlayPlane(OutputId outputId, const OverlayPlaneBuffer& buffer, int acquireSyncFd) override;
    void clearOverlayPlanes(OutputId outputId) override;
    void applyInputDeviceConfig(const TouchpadConfig& touchpad, const TabletConfig& tablet) override;
    void applyInputDeviceConfig(const InputDeviceConfigs& configs) override;
    [[nodiscard]] std::vector<InputDeviceInfo> listInputDevices() const override;

    /// Trigger a connector hotplug / link-status reprobe explicitly (also called from udev).
    bool handleHotplug();

    /// Drain pending DRM page flips explicitly (also called from dispatchEvents).
    bool dispatchPageFlips();

    [[nodiscard]] KmsDevice& kms() noexcept
    {
        return m_kms;
    }

    [[nodiscard]] const KmsDevice& kms() const noexcept
    {
        return m_kms;
    }

    [[nodiscard]] std::size_t secondaryGpuCount() const noexcept
    {
        return m_secondaryCards.size();
    }

    [[nodiscard]] KmsDevice* secondaryKms(std::size_t index) noexcept
    {
        return index < m_secondaryCards.size() ? m_secondaryCards[index].kms.get() : nullptr;
    }

    [[nodiscard]] const KmsDevice* secondaryKms(std::size_t index) const noexcept
    {
        return index < m_secondaryCards.size() ? m_secondaryCards[index].kms.get() : nullptr;
    }

    [[nodiscard]] SeatSession& seat() noexcept
    {
        return m_seat;
    }

    [[nodiscard]] bool isSessionActive() const noexcept
    {
        return m_kms.isSessionActive();
    }

    [[nodiscard]] std::uint64_t pageFlipsCompleted() const noexcept
    {
        return m_pageFlipsCompleted;
    }

private:
    struct SecondaryGpuCard
    {
        std::unique_ptr<KmsDevice> kms;
        int seatDevId = -1;
        int drmFd = -1;
        dev_t drmDeviceId = 0;
        std::uint32_t epollTag = 0;
        std::string cardLabel;
    };

    static void onSeatEnabled(void* userData);
    static void onSeatDisabled(void* userData);
    static void onSwitchVtRequested(void* userData, int vtNumber);
    static void onEmergencyQuitRequested(void* userData);

    void registerEpollFd(int fd, std::uint32_t tag);
    void unregisterEpollFd(int fd);
    /// Repaint an output after a configuration of several cards failed. When its card could not go back to the old
    /// state, the compositor takes the state of the hardware.
    void syncOutputAfterRollback(const KmsDevice& kms, OutputId outputId, bool restored);
    [[nodiscard]] KmsDevice* kmsForOutput(OutputId outputId, dev_t* outDev = nullptr,
                                          bool* outIsSecondary = nullptr) noexcept;
    [[nodiscard]] const KmsDevice* kmsForOutput(OutputId outputId, dev_t* outDev = nullptr,
                                                bool* outIsSecondary = nullptr) const noexcept;
    [[nodiscard]] bool dispatchPageFlipsForKms(KmsDevice& kms);
    [[nodiscard]] bool handleHotplugForKms(KmsDevice& kms, std::string_view cardLabel, bool& outTopologyChanged);
    void detachSecondaryCard(std::size_t index);
    void shutdownSecondaryCards(std::vector<OutputId>* outRemovedOutputs);
    [[nodiscard]] OutputSpec buildOutputSpec(const KmsConnectorInfo& conn, const KmsOutput& out, std::int32_t posX,
                                             std::string_view cardLabel = {}) const;
    [[nodiscard]] std::int32_t nextOutputX() const noexcept;

    DrmBackendOptions m_options;
    bool m_hasCustomKmsOps = false;
    Compositor* m_compositor = nullptr;
    SeatSession m_seat;
    UdevMonitor m_udev;
    KmsDevice m_kms;
    std::vector<SecondaryGpuCard> m_secondaryCards;
    std::uint32_t m_nextSecondaryEpollTag = 100;
    LibinputManager m_libinput;

    int m_epollFd = -1;
    int m_drmDeviceSeatId = -1;
    int m_drmFd = -1;
    dev_t m_drmDeviceId = 0;

    void (*m_quitCallback)(void*) = nullptr;
    void* m_quitUserData = nullptr;
    /// Tells the compositor when the hardware refused the HDR of the last frame of @p outputId.
    void followHdrRefusal(KmsDevice& kms, OutputId outputId);

    void (*m_frameReadyCallback)(void*, OutputId) = nullptr;
    void* m_frameReadyUserData = nullptr;

    std::uint64_t m_pageFlipsCompleted = 0;
    bool m_started = false;
};

} // namespace Phosphor
