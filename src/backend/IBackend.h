// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>
#include <core/RectRegion.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Phosphor {

/// Specification for one output (parsed from `--output WxH@scale[+x,y]`).
struct OutputSpec
{
    std::string name;
    std::int32_t width = 1920;
    std::int32_t height = 1080;
    std::int32_t refreshMilliHz = 60000;
    std::int32_t x = 0;
    std::int32_t y = 0;
    double scale = 1.0;
};

/**
 * @brief Parse a CLI output specification of the form `WxH[@scale][+x,y]`.
 *
 * Examples:
 * - `1920x1080` -> 1920x1080 @ 1.0 at (0, 0)
 * - `2560x1440@2` -> 2560x1440 @ 2.0 at (0, 0)
 * - `1920x1080@1.5+1920,0` -> 1920x1080 @ 1.5 at (1920, 0)
 * - `1920x1080+-1920,0` -> 1920x1080 @ 1.0 at (-1920, 0)
 *
 * Rejects non-positive width, height, or scale, and malformed trailing text.
 */
[[nodiscard]] std::optional<OutputSpec> parseOutputSpec(std::string_view spec);

/// Hot per-output state stored in the compositor's output SlotMap.
struct OutputHot
{
    RectI logicalGeometry;
    std::int32_t pixelWidth = 1920;
    std::int32_t pixelHeight = 1080;
    std::int32_t refreshMilliHz = 60000;
    std::int32_t wlScale = 1;
    double fractionalScale = 1.0;
    std::int32_t transform = 0;
    std::uint32_t bitIndex = 0;
    NodeId sceneNode;
    bool enabled = true;
};

/// Cold per-output metadata (strings, EDID identifiers, Wayland global handle).
struct OutputCold
{
    std::string name;
    std::string description;
    std::string make;
    std::string model;
    std::string serial;
};

class Compositor;

/**
 * @brief Abstract backend interface (Headless, Nested, DRM) owned by Compositor
 *        via std::unique_ptr (workspace#32 rule 9).
 */
class IBackend
{
public:
    IBackend() = default;
    virtual ~IBackend() = default;

    IBackend(const IBackend&) = delete;
    IBackend& operator=(const IBackend&) = delete;

    [[nodiscard]] virtual std::string_view name() const noexcept = 0;
    [[nodiscard]] virtual bool start(Compositor& compositor) = 0;
    virtual void stop(Compositor& compositor) = 0;
};

} // namespace Phosphor
