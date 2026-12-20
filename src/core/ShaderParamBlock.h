// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/FramePlan.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace Phosphor {

/// The custom shader parameters of one resolved pack stage, decoded once when the stage resolves.
/// A frame copies the set slots into its CustomShaderDrawData and allocates nothing.
struct ShaderParamBlock
{
    static constexpr std::size_t kParamVectors = 8;
    static constexpr std::size_t kParamComponents = 4;
    static constexpr std::size_t kColors = 16;

    std::array<std::array<float, kParamComponents>, kParamVectors> params{};
    std::array<std::array<float, 4>, kColors> colors{};
    /// Bit (vector * 4 + component) is set when the pack gives that customParams component.
    std::uint32_t paramMask = 0;
    /// Bit (index) is set when the pack gives that customColors entry.
    std::uint16_t colorMask = 0;

    [[nodiscard]] constexpr bool isEmpty() const noexcept
    {
        return paramMask == 0 && colorMask == 0;
    }

    /// Write the set slots into @p outData. Slots that the pack does not give keep their value.
    constexpr void applyTo(CustomShaderDrawData& outData) const noexcept
    {
        for (std::size_t vec = 0; paramMask != 0 && vec < kParamVectors; ++vec) {
            for (std::size_t comp = 0; comp < kParamComponents; ++comp) {
                if ((paramMask >> (vec * kParamComponents + comp)) & 1u) {
                    outData.customParams[vec][comp] = params[vec][comp];
                }
            }
        }
        for (std::size_t idx = 0; colorMask != 0 && idx < kColors; ++idx) {
            if ((colorMask >> idx) & 1u) {
                outData.customColors[idx] = colors[idx];
            }
        }
    }
};
static_assert(std::is_trivially_copyable_v<ShaderParamBlock>);

} // namespace Phosphor
