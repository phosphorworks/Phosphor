// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <string_view>

namespace Phosphor {

/// Name of the environment variable that turns the Vulkan validation layers on ("1").
inline constexpr std::string_view kVulkanValidationEnvVar = "PHOSPHOR_VULKAN_VALIDATION";

/**
 * @brief Decide whether the compositor loads the Vulkan validation layers.
 *
 * Validation costs a large part of the CPU time of each frame, so it has its
 * own switch. `--test-mode` (capture and dump IPC) does not turn it on.
 *
 * Validation is off in every build type unless the `--vulkan-validation` flag
 * or the environment value (`1`, `true` or `on`) asks for it.
 *
 * @param flagSet      `--vulkan-validation` is on the command line.
 * @param envValue     Value of `PHOSPHOR_VULKAN_VALIDATION` (empty when unset).
 */
[[nodiscard]] constexpr bool resolveVulkanValidation(bool flagSet, std::string_view envValue) noexcept
{
    return flagSet || envValue == "1" || envValue == "true" || envValue == "on";
}

} // namespace Phosphor
