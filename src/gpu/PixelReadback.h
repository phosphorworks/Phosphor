// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <rhi/qrhi.h>

#include <cstddef>
#include <cstdint>
#include <drm_fourcc.h>

namespace Phosphor {

/// True for the 10-bit DRM formats that keep red and blue in the other order than the A2B10G10R10 texture that
/// holds them, so a shader or a read-back swaps the two.
[[nodiscard]] constexpr bool isSwizzled10BitDrmFormat(std::uint32_t drmFormat) noexcept
{
    return drmFormat == DRM_FORMAT_XRGB2101010 || drmFormat == DRM_FORMAT_ARGB2101010;
}

/**
 * @brief Convert the read-back bytes of a texture into RGBA8888 rows, top row first.
 *
 * @p src holds @p height rows of @p width pixels with 4 bytes each and no padding. RGBA8 rows are copied, and BGRA8
 * rows swap red and blue. RGB10A2 keeps the top 8 bits of each channel and makes the pixel opaque. @p swizzle10Rb
 * swaps red and blue of RGB10A2, for a buffer that holds XRGB2101010 or ARGB2101010. @p flipY reads the source rows
 * from the bottom up.
 *
 * @return false for another format, for a size of 0, for a @p dstStride below 4 bytes per pixel or for too few
 * source bytes.
 */
[[nodiscard]] bool convertReadbackToRgba(const std::uint8_t* src, std::size_t srcSize, QRhiTexture::Format format,
                                         bool swizzle10Rb, bool flipY, std::int32_t width, std::int32_t height,
                                         std::uint8_t* dst, std::int32_t dstStride);

} // namespace Phosphor
