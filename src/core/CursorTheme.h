// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Phosphor {

/// Decoded RGBA8888 (premultiplied) XCursor image frame with hotspot.
struct CursorBitmap
{
    std::int32_t width = 0;
    std::int32_t height = 0;
    std::int32_t hotspotX = 0;
    std::int32_t hotspotY = 0;
    std::vector<std::uint8_t> rgbaPixels;

    [[nodiscard]] bool isValid() const noexcept
    {
        return width > 0 && height > 0
            && rgbaPixels.size() == static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4u;
    }
};

/// Map a wp_cursor_shape_device_v1::shape value (1..34) to ordered CSS/XCursor names.
[[nodiscard]] std::vector<std::string_view> cursorShapeNames(std::uint32_t wpShape);

/// Parse a binary XCursor file buffer and extract the frame closest to @p nominalSize.
[[nodiscard]] CursorBitmap parseXcursorBytes(const std::uint8_t* data, std::size_t size, std::int32_t nominalSize);

/// Scan standard icon directories ($XDG_DATA_HOME/icons, ~/.icons, /usr/share/icons)
/// and return sorted unique theme names containing a `cursors/` subdirectory.
[[nodiscard]] std::vector<std::string> discoverCursorThemes();

/// Lightweight Qt-free cache of XCursor theme bitmaps keyed by (theme, nominalSize, wpShape).
class CursorThemeCache
{
public:
    void clear();

    /// Load or fetch the cached RGBA8888 bitmap for @p theme, @p nominalSize, and @p wpShape.
    /// Returns nullptr when no matching XCursor file exists on disk.
    [[nodiscard]] const CursorBitmap* resolve(std::string_view theme, std::int32_t nominalSize, std::uint32_t wpShape);

private:
    struct CacheKey
    {
        std::string theme;
        std::int32_t nominalSize = 24;
        std::uint32_t wpShape = 1;

        bool operator==(const CacheKey&) const noexcept = default;
    };

    struct CacheKeyHash
    {
        std::size_t operator()(const CacheKey& k) const noexcept;
    };

    std::unordered_map<CacheKey, CursorBitmap, CacheKeyHash> m_cache;
};

} // namespace Phosphor
