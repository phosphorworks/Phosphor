// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Phosphor {

inline constexpr std::string_view kDefaultCursorTheme = "Phosphor";
inline constexpr std::int32_t kDefaultCursorSize = 24;
inline constexpr std::int32_t kMinCursorSize = 8;
inline constexpr std::int32_t kMaxCursorSize = 256;
inline constexpr std::uint32_t kMinCursorShape = 1;
inline constexpr std::uint32_t kMaxCursorShape = 34;

/// Decoded RGBA8888 (premultiplied) XCursor or built-in fallback image frame with hotspot.
struct CursorBitmap
{
    std::int32_t width = 0;
    std::int32_t height = 0;
    std::int32_t hotspotX = 0;
    std::int32_t hotspotY = 0;
    std::uint32_t nominalSize = 0;
    std::uint64_t contentSerial = 0;
    bool fromXCursor = false;
    std::vector<std::uint8_t> rgbaPixels;

    [[nodiscard]] bool isValid() const noexcept
    {
        return width > 0 && height > 0 && width <= kMaxCursorSize && height <= kMaxCursorSize && hotspotX >= 0
            && hotspotX <= width && hotspotY >= 0 && hotspotY <= height
            && rgbaPixels.size() == static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4u;
    }
};

/// Resolve the effective cursor theme name using the precedence:
/// explicit @p configuredTheme > `$XCURSOR_THEME` environment variable > `kDefaultCursorTheme` ("Phosphor").
/// Rejects path traversal components (`/`, `\`, `.`, `..`).
[[nodiscard]] std::string resolveEffectiveCursorTheme(std::string_view configuredTheme);

/// Clamp an arbitrary cursor shape integer into the valid wp_cursor_shape_device_v1 range (1..34).
/// Unknown shapes map to shape 1 (default).
[[nodiscard]] std::uint32_t normalizeCursorShape(std::uint32_t wpShape) noexcept;

/// Map a wp_cursor_shape_device_v1::shape value (1..34) to ordered CSS/XCursor names.
[[nodiscard]] std::vector<std::string_view> cursorShapeNames(std::uint32_t wpShape);

/// Parse a binary XCursor file buffer and extract the frame closest to @p nominalSize.
[[nodiscard]] CursorBitmap parseXcursorBytes(const std::uint8_t* data, std::size_t size, std::int32_t nominalSize);

/// Load an XCursor file from @p path using bounded regular-file I/O (`O_NONBLOCK` + `fstat`
/// `S_ISREG` + size cap + targeted `pread` of header, TOC, and chosen image chunk).
[[nodiscard]] CursorBitmap loadXcursorFile(const std::string& path, std::int32_t nominalSize);

/// Rasterize an antialiased built-in cursor fallback (white interior, crisp dark outline,
/// subtle drop shadow, transparent corners) for @p wpShape at @p pixelSize.
[[nodiscard]] CursorBitmap rasterizeFallbackCursor(std::uint32_t wpShape, std::int32_t pixelSize,
                                                   std::uint64_t contentSerial = 1);

/// Copy (when dimensions match) or bilinearly resample premultiplied RGBA8888 pixels into
/// a caller-supplied destination buffer.
void copyOrScaleRgbaPremul(const std::uint8_t* srcRgba, std::int32_t srcW, std::int32_t srcH, std::uint8_t* dstRgba,
                           std::int32_t dstW, std::int32_t dstH, std::int32_t dstStride) noexcept;

/// Scan cursor search directories ($XCURSOR_PATH or standard icon directories)
/// and return sorted unique theme names containing a `cursors/` subdirectory.
[[nodiscard]] std::vector<std::string> discoverCursorThemes();

/// Lightweight Qt-free cache of XCursor theme and built-in fallback bitmaps
/// keyed by (theme, nominalSize, wpShape).
class CursorThemeCache
{
public:
    void clear();

    /// Override icon search directories (primarily for deterministic isolated tests).
    /// Passing an empty vector disables filesystem lookup so built-in fallbacks are used.
    void setSearchPathsOverride(std::vector<std::string> paths);

    /// Restore default environment-driven search directories ($XCURSOR_PATH / freedesktop dirs).
    void clearSearchPathsOverride();

    /// Load or fetch the cached RGBA8888 XCursor bitmap for @p theme, @p nominalSize, and @p wpShape.
    /// Returns nullptr when no matching XCursor file exists on disk.
    [[nodiscard]] const CursorBitmap* resolve(std::string_view theme, std::int32_t nominalSize, std::uint32_t wpShape);

    /// Resolve the cached XCursor bitmap for @p theme, @p nominalSize, and @p wpShape.
    /// Falls back to a built-in cursor bitmap when missing. Always returns a valid bitmap.
    [[nodiscard]] const CursorBitmap& resolveOrFallback(std::string_view theme, std::int32_t nominalSize,
                                                        std::uint32_t wpShape);

private:
    struct CacheKey
    {
        std::string theme;
        std::int32_t nominalSize = kDefaultCursorSize;
        std::uint32_t wpShape = kMinCursorShape;

        bool operator==(const CacheKey&) const noexcept = default;
    };

    struct CacheKeyHash
    {
        std::size_t operator()(const CacheKey& k) const noexcept;
    };

    struct CachedEntry
    {
        CursorBitmap bitmap;
        std::uint64_t lastUsedTick = 0;
    };

    [[nodiscard]] CursorBitmap loadFromDisk(std::string_view theme, std::int32_t clampedSize,
                                            std::uint32_t normShape) const;
    static void evictOldestEntry(std::unordered_map<CacheKey, CachedEntry, CacheKeyHash>& cache) noexcept;

    std::unordered_map<CacheKey, CachedEntry, CacheKeyHash> m_xcursorCache;
    std::unordered_map<CacheKey, CachedEntry, CacheKeyHash> m_fallbackCache;
    std::vector<std::string> m_searchPathsOverride;
    bool m_hasSearchPathsOverride = false;
    std::uint64_t m_lruTick = 0;
};

} // namespace Phosphor
