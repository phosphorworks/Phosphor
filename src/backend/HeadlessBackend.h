// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <backend/IBackend.h>

#include <vector>

namespace Phosphor {

/**
 * @brief Headless compositor backend creating virtual outputs from CLI
 *        `--output WxH@scale[+x,y]` specifications.
 *
 * Needs no display server or KMS device so CI and unit tests can connect real
 * Wayland clients (wayland-info, foot, protocol test harnesses).
 */
class HeadlessBackend final : public IBackend
{
public:
    explicit HeadlessBackend(std::vector<OutputSpec> specs = {});
    ~HeadlessBackend() override = default;

    [[nodiscard]] std::string_view name() const noexcept override
    {
        return "headless";
    }

    [[nodiscard]] bool start(Compositor& compositor) override;
    void stop(Compositor& compositor) override;

    [[nodiscard]] bool setOutputHdr(OutputId, bool, const ColorImageDescription&) override
    {
        return true;
    }

    [[nodiscard]] const std::vector<OutputId>& createdOutputs() const noexcept
    {
        return m_outputIds;
    }

private:
    std::vector<OutputSpec> m_specs;
    std::vector<OutputId> m_outputIds;
};

} // namespace Phosphor
