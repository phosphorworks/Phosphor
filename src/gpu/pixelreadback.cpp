// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <gpu/PixelReadback.h>

#include <cstring>

namespace Phosphor {

bool convertReadbackToRgba(const std::uint8_t* src, std::size_t srcSize, QRhiTexture::Format format, bool swizzle10Rb,
                           bool flipY, std::int32_t width, std::int32_t height, std::uint8_t* dst,
                           std::int32_t dstStride)
{
    if (!src || !dst || width <= 0 || height <= 0
        || static_cast<std::int64_t>(dstStride) < static_cast<std::int64_t>(width) * 4) {
        return false;
    }
    if (format != QRhiTexture::RGBA8 && format != QRhiTexture::BGRA8 && format != QRhiTexture::RGB10A2) {
        return false;
    }
    const std::size_t rowBytes = static_cast<std::size_t>(width) * 4;
    if (srcSize < rowBytes * static_cast<std::size_t>(height)) {
        return false;
    }
    for (std::int32_t y = 0; y < height; ++y) {
        const std::int32_t srcY = flipY ? (height - 1 - y) : y;
        const std::uint8_t* const sRow = src + static_cast<std::size_t>(srcY) * rowBytes;
        std::uint8_t* const dRow = dst + static_cast<std::size_t>(y) * static_cast<std::size_t>(dstStride);
        if (format == QRhiTexture::RGBA8) {
            std::memcpy(dRow, sRow, rowBytes);
            continue;
        }
        for (std::int32_t x = 0; x < width; ++x) {
            const std::size_t off = static_cast<std::size_t>(x) * 4;
            if (format == QRhiTexture::BGRA8) {
                dRow[off + 0] = sRow[off + 2];
                dRow[off + 1] = sRow[off + 1];
                dRow[off + 2] = sRow[off + 0];
                dRow[off + 3] = sRow[off + 3];
                continue;
            }
            std::uint32_t packed = 0;
            std::memcpy(&packed, sRow + off, 4);
            const auto c0 = static_cast<std::uint8_t>((packed & 0x3FFu) >> 2);
            const auto c1 = static_cast<std::uint8_t>(((packed >> 10) & 0x3FFu) >> 2);
            const auto c2 = static_cast<std::uint8_t>(((packed >> 20) & 0x3FFu) >> 2);
            dRow[off + 0] = swizzle10Rb ? c2 : c0;
            dRow[off + 1] = c1;
            dRow[off + 2] = swizzle10Rb ? c0 : c2;
            dRow[off + 3] = 255u;
        }
    }
    return true;
}

} // namespace Phosphor
