// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <core/CursorTheme.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <set>

namespace Phosphor {

namespace {

constexpr std::uint32_t kXcursorMagic = 0x72756358u; // "Xcur" LE
constexpr std::uint32_t kXcursorImageType = 0xfffd0002u;
constexpr std::size_t kMaxCursorFileBytes = 8u * 1024u * 1024u;
constexpr std::uint32_t kMaxCursorDim = 512u;

[[nodiscard]] std::uint32_t readLe32(const std::uint8_t* p) noexcept
{
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8u)
        | (static_cast<std::uint32_t>(p[2]) << 16u) | (static_cast<std::uint32_t>(p[3]) << 24u);
}

[[nodiscard]] std::vector<std::filesystem::path> iconSearchRoots()
{
    std::vector<std::filesystem::path> roots;
    auto pushUnique = [&](const std::filesystem::path& p) {
        if (p.empty()) {
            return;
        }
        if (std::find(roots.begin(), roots.end(), p) == roots.end()) {
            roots.push_back(p);
        }
    };

    if (const char* xdgDataHome = std::getenv("XDG_DATA_HOME"); xdgDataHome && xdgDataHome[0] != '\0') {
        pushUnique(std::filesystem::path(xdgDataHome) / "icons");
    } else if (const char* home = std::getenv("HOME"); home && home[0] != '\0') {
        pushUnique(std::filesystem::path(home) / ".local" / "share" / "icons");
    }
    if (const char* home = std::getenv("HOME"); home && home[0] != '\0') {
        pushUnique(std::filesystem::path(home) / ".icons");
    }
    if (const char* xdgDataDirs = std::getenv("XDG_DATA_DIRS"); xdgDataDirs && xdgDataDirs[0] != '\0') {
        std::string_view dirs(xdgDataDirs);
        std::size_t pos = 0;
        while (pos <= dirs.size()) {
            const std::size_t sep = dirs.find(':', pos);
            const std::string_view part =
                (sep == std::string_view::npos) ? dirs.substr(pos) : dirs.substr(pos, sep - pos);
            if (!part.empty()) {
                pushUnique(std::filesystem::path(part) / "icons");
            }
            if (sep == std::string_view::npos) {
                break;
            }
            pos = sep + 1;
        }
    }
    pushUnique("/usr/local/share/icons");
    pushUnique("/usr/share/icons");
    pushUnique("/usr/share/pixmaps");
    return roots;
}

[[nodiscard]] std::vector<std::string> readThemeInherits(const std::filesystem::path& indexThemePath)
{
    std::vector<std::string> inherited;
    std::ifstream in(indexThemePath);
    if (!in.is_open()) {
        return inherited;
    }
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind("Inherits=", 0) != 0) {
            continue;
        }
        std::string_view rest = std::string_view(line).substr(9);
        std::size_t pos = 0;
        while (pos <= rest.size()) {
            const std::size_t sep = rest.find_first_of(",;", pos);
            std::string_view tok = (sep == std::string_view::npos) ? rest.substr(pos) : rest.substr(pos, sep - pos);
            while (!tok.empty() && (tok.front() == ' ' || tok.front() == '\t' || tok.front() == '\r')) {
                tok.remove_prefix(1);
            }
            while (!tok.empty() && (tok.back() == ' ' || tok.back() == '\t' || tok.back() == '\r')) {
                tok.remove_suffix(1);
            }
            if (!tok.empty()) {
                inherited.emplace_back(tok);
            }
            if (sep == std::string_view::npos) {
                break;
            }
            pos = sep + 1;
        }
        break;
    }
    return inherited;
}

[[nodiscard]] CursorBitmap loadCursorFile(const std::filesystem::path& filePath, std::int32_t nominalSize)
{
    std::error_code ec;
    const auto fsize = std::filesystem::file_size(filePath, ec);
    if (ec || fsize < 16u || fsize > kMaxCursorFileBytes) {
        return {};
    }
    std::ifstream in(filePath, std::ios::binary);
    if (!in.is_open()) {
        return {};
    }
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(fsize));
    if (!in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()))) {
        return {};
    }
    return parseXcursorBytes(bytes.data(), bytes.size(), nominalSize);
}

} // namespace

std::vector<std::string_view> cursorShapeNames(std::uint32_t wpShape)
{
    switch (wpShape) {
    case 1: // default
        return {"default", "left_ptr", "arrow"};
    case 2: // context_menu
        return {"context-menu", "left_ptr"};
    case 3: // help
        return {"help", "question_arrow", "left_ptr_help"};
    case 4: // pointer
        return {"pointer", "hand2", "hand1"};
    case 5: // progress
        return {"progress", "left_ptr_watch", "half-busy"};
    case 6: // wait
        return {"wait", "watch"};
    case 7: // cell
        return {"cell", "plus"};
    case 8: // crosshair
        return {"crosshair", "cross", "tcross"};
    case 9: // text
        return {"text", "xterm", "ibeam"};
    case 10: // vertical_text
        return {"vertical-text", "xterm"};
    case 11: // alias
        return {"alias", "dnd-link", "link"};
    case 12: // copy
        return {"copy", "dnd-copy", "plus"};
    case 13: // move
        return {"move", "fleur", "dnd-move"};
    case 14: // no_drop
        return {"no-drop", "dnd-no-drop", "crossed_circle"};
    case 15: // not_allowed
        return {"not-allowed", "crossed_circle", "forbidden"};
    case 16: // grab
        return {"grab", "openhand", "hand1"};
    case 17: // grabbing
        return {"grabbing", "closedhand", "dnd-move"};
    case 18: // e_resize
        return {"e-resize", "right_side", "sb_h_double_arrow"};
    case 19: // n_resize
        return {"n-resize", "top_side", "sb_v_double_arrow"};
    case 20: // ne_resize
        return {"ne-resize", "top_right_corner", "size_bdiag"};
    case 21: // nw_resize
        return {"nw-resize", "top_left_corner", "size_fdiag"};
    case 22: // s_resize
        return {"s-resize", "bottom_side", "sb_v_double_arrow"};
    case 23: // se_resize
        return {"se-resize", "bottom_right_corner", "size_fdiag"};
    case 24: // sw_resize
        return {"sw-resize", "bottom_left_corner", "size_bdiag"};
    case 25: // w_resize
        return {"w-resize", "left_side", "sb_h_double_arrow"};
    case 26: // ew_resize
        return {"ew-resize", "sb_h_double_arrow", "h_double_arrow", "size_hor"};
    case 27: // ns_resize
        return {"ns-resize", "sb_v_double_arrow", "v_double_arrow", "size_ver"};
    case 28: // nesw_resize
        return {"nesw-resize", "fd_double_arrow", "size_bdiag"};
    case 29: // nwse_resize
        return {"nwse-resize", "bd_double_arrow", "size_fdiag"};
    case 30: // col_resize
        return {"col-resize", "split_h", "sb_h_double_arrow"};
    case 31: // row_resize
        return {"row-resize", "split_v", "sb_v_double_arrow"};
    case 32: // all_scroll
        return {"all-scroll", "fleur", "move"};
    case 33: // zoom_in
        return {"zoom-in", "default"};
    case 34: // zoom_out
        return {"zoom-out", "default"};
    default:
        return {"default", "left_ptr"};
    }
}

CursorBitmap parseXcursorBytes(const std::uint8_t* data, std::size_t size, std::int32_t nominalSize)
{
    if (!data || size < 16u || readLe32(data) != kXcursorMagic) {
        return {};
    }
    const std::uint32_t headerSize = readLe32(data + 4u);
    const std::uint32_t ntoc = readLe32(data + 12u);
    if (headerSize < 16u || headerSize > size || ntoc == 0u || ntoc > 4096u) {
        return {};
    }
    const std::size_t tocEnd = static_cast<std::size_t>(headerSize) + static_cast<std::size_t>(ntoc) * 12u;
    if (tocEnd > size) {
        return {};
    }

    const std::int64_t wantSize = std::clamp<std::int64_t>(nominalSize, 8, 256);
    std::uint32_t bestOffset = 0;
    std::int64_t bestDiff = std::numeric_limits<std::int64_t>::max();

    for (std::uint32_t i = 0; i < ntoc; ++i) {
        const std::size_t entryOff = static_cast<std::size_t>(headerSize) + static_cast<std::size_t>(i) * 12u;
        const std::uint32_t type = readLe32(data + entryOff);
        const std::uint32_t subtype = readLe32(data + entryOff + 4u);
        const std::uint32_t pos = readLe32(data + entryOff + 8u);
        if (type != kXcursorImageType) {
            continue;
        }
        const std::int64_t diff = std::abs(static_cast<std::int64_t>(subtype) - wantSize);
        if (diff < bestDiff) {
            bestDiff = diff;
            bestOffset = pos;
        }
    }

    const std::size_t offsetSz = static_cast<std::size_t>(bestOffset);
    if (bestDiff == std::numeric_limits<std::int64_t>::max() || offsetSz > size || size - offsetSz < 36u) {
        return {};
    }

    const std::uint32_t chunkHeader = readLe32(data + bestOffset);
    const std::uint32_t chunkType = readLe32(data + bestOffset + 4u);
    if (chunkHeader < 36u || chunkType != kXcursorImageType) {
        return {};
    }
    const std::uint32_t w = readLe32(data + bestOffset + 16u);
    const std::uint32_t h = readLe32(data + bestOffset + 20u);
    const std::uint32_t xhot = readLe32(data + bestOffset + 24u);
    const std::uint32_t yhot = readLe32(data + bestOffset + 28u);
    if (w == 0u || h == 0u || w > kMaxCursorDim || h > kMaxCursorDim) {
        return {};
    }
    const std::size_t pixelCount = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    const std::size_t pixelBytes = pixelCount * 4u;
    const std::size_t pixelStart = static_cast<std::size_t>(bestOffset) + static_cast<std::size_t>(chunkHeader);
    if (pixelStart > size || pixelBytes > size - pixelStart) {
        return {};
    }

    CursorBitmap out;
    out.width = static_cast<std::int32_t>(w);
    out.height = static_cast<std::int32_t>(h);
    out.hotspotX = static_cast<std::int32_t>(std::min<std::uint32_t>(xhot, w - 1u));
    out.hotspotY = static_cast<std::int32_t>(std::min<std::uint32_t>(yhot, h - 1u));
    out.rgbaPixels.resize(pixelBytes);

    // XCursor pixels are 32-bit little-endian premultiplied ARGB (bytes B, G, R, A).
    const std::uint8_t* src = data + pixelStart;
    for (std::size_t i = 0; i < pixelBytes; i += 4u) {
        out.rgbaPixels[i + 0u] = src[i + 2u];
        out.rgbaPixels[i + 1u] = src[i + 1u];
        out.rgbaPixels[i + 2u] = src[i + 0u];
        out.rgbaPixels[i + 3u] = src[i + 3u];
    }
    return out;
}

std::vector<std::string> discoverCursorThemes()
{
    std::set<std::string> found;
    const auto roots = iconSearchRoots();
    for (const auto& root : roots) {
        std::error_code dirEc;
        if (!std::filesystem::is_directory(root, dirEc)) {
            continue;
        }
        std::error_code iterEc;
        for (const auto& entry : std::filesystem::directory_iterator(root, iterEc)) {
            std::error_code entryEc;
            if (!entry.is_directory(entryEc) || entryEc) {
                continue;
            }
            const auto cursorsDir = entry.path() / "cursors";
            if (std::filesystem::is_directory(cursorsDir, entryEc) && !entryEc) {
                const std::string name = entry.path().filename().string();
                if (!name.empty() && name != "default") {
                    found.insert(name);
                }
            }
        }
    }
    return std::vector<std::string>(found.begin(), found.end());
}

std::size_t CursorThemeCache::CacheKeyHash::operator()(const CacheKey& k) const noexcept
{
    std::size_t h = std::hash<std::string>{}(k.theme);
    h ^= std::hash<std::int32_t>{}(k.nominalSize) + 0x9e3779b9u + (h << 6u) + (h >> 2u);
    h ^= std::hash<std::uint32_t>{}(k.wpShape) + 0x9e3779b9u + (h << 6u) + (h >> 2u);
    return h;
}

void CursorThemeCache::clear()
{
    m_cache.clear();
}

const CursorBitmap* CursorThemeCache::resolve(std::string_view theme, std::int32_t nominalSize, std::uint32_t wpShape)
{
    const std::int32_t clampedSize = std::clamp<std::int32_t>(nominalSize, 16, 96);
    CacheKey key{std::string(theme), clampedSize, wpShape};
    if (const auto it = m_cache.find(key); it != m_cache.end()) {
        return it->second.isValid() ? &it->second : nullptr;
    }

    auto isSafeThemeName = [](std::string_view name) noexcept -> bool {
        if (name.empty() || name == "." || name == "..") {
            return false;
        }
        for (char ch : name) {
            if (ch == '/' || ch == '\\' || ch == '\0') {
                return false;
            }
        }
        return true;
    };

    const auto roots = iconSearchRoots();
    const auto names = cursorShapeNames(wpShape);

    // Traverse the requested theme and its Inherits= chain first, then fall back to global defaults.
    std::vector<std::string> themeQueue;
    if (isSafeThemeName(theme)) {
        themeQueue.emplace_back(theme);
    }
    const std::array<std::string_view, 3> globalFallbacks{"default", "breeze_cursors", "Adwaita"};
    bool fallbacksQueued = false;

    std::set<std::string> visited;
    CursorBitmap loaded;
    for (std::size_t qi = 0; !loaded.isValid() && visited.size() < 16u; ++qi) {
        if (qi >= themeQueue.size()) {
            if (fallbacksQueued) {
                break;
            }
            fallbacksQueued = true;
            for (const std::string_view fb : globalFallbacks) {
                themeQueue.emplace_back(fb);
            }
            if (qi >= themeQueue.size()) {
                break;
            }
        }
        const std::string currentTheme = themeQueue[qi];
        if (!isSafeThemeName(currentTheme) || !visited.insert(currentTheme).second) {
            continue;
        }
        for (const auto& root : roots) {
            const auto themeDir = root / currentTheme;
            std::error_code ec;
            if (!std::filesystem::is_directory(themeDir, ec) || ec) {
                continue;
            }
            const auto cursorsDir = themeDir / "cursors";
            if (std::filesystem::is_directory(cursorsDir, ec) && !ec) {
                for (const std::string_view shapeName : names) {
                    const auto candidate = cursorsDir / std::string(shapeName);
                    std::error_code fileEc;
                    if (std::filesystem::is_regular_file(candidate, fileEc) && !fileEc) {
                        loaded = loadCursorFile(candidate, clampedSize);
                        if (loaded.isValid()) {
                            break;
                        }
                    }
                }
                if (loaded.isValid()) {
                    break;
                }
            }
            const auto indexFile = themeDir / "index.theme";
            std::error_code idxEc;
            if (std::filesystem::is_regular_file(indexFile, idxEc) && !idxEc) {
                for (const std::string& parent : readThemeInherits(indexFile)) {
                    if (isSafeThemeName(parent) && visited.find(parent) == visited.end()) {
                        themeQueue.push_back(parent);
                    }
                }
            }
        }
    }

    auto [it, _] = m_cache.emplace(std::move(key), std::move(loaded));
    return it->second.isValid() ? &it->second : nullptr;
}

} // namespace Phosphor
