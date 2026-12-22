// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <core/CursorTheme.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <limits>
#include <set>
#include <span>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>

namespace Phosphor {

namespace {

constexpr std::uint32_t kXcursorMagic = 0x72756358u; // "Xcur" LE
constexpr std::uint32_t kXcursorImageType = 0xfffd0002u;
constexpr std::uint32_t kXcursorFileHeaderMinBytes = 16u;
constexpr std::uint32_t kXcursorTocEntryBytes = 12u;
constexpr std::uint32_t kXcursorImageHeaderMinBytes = 36u;
constexpr std::uint32_t kMaxXcursorTocEntries = 4096u;
constexpr std::uint64_t kMaxCursorFileBytes = 64ULL * 1024ULL * 1024ULL;
constexpr std::size_t kMaxIndexThemeBytes = 256u * 1024u;
constexpr std::size_t kMaxInheritanceDepth = 16u;
constexpr std::size_t kMaxVisitedThemes = 64u;
constexpr std::size_t kMaxCacheEntries = 128u;

std::atomic<std::uint64_t> gNextCursorBitmapSerial{1};

[[nodiscard]] std::uint64_t nextCursorBitmapSerial() noexcept
{
    return gNextCursorBitmapSerial.fetch_add(1u, std::memory_order_relaxed);
}

struct ScopedFd
{
    int fd = -1;
    explicit ScopedFd(int f) noexcept
        : fd(f)
    {
    }
    ~ScopedFd()
    {
        if (fd >= 0) {
            ::close(fd);
        }
    }
    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;
};

[[nodiscard]] std::uint32_t readLe32(const std::uint8_t* p) noexcept
{
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8u)
        | (static_cast<std::uint32_t>(p[2]) << 16u) | (static_cast<std::uint32_t>(p[3]) << 24u);
}

[[nodiscard]] bool preadExact(int fd, std::uint8_t* dst, std::size_t count, std::uint64_t offset) noexcept
{
    std::size_t done = 0;
    while (done < count) {
        const ssize_t n = ::pread(fd, dst + done, count - done, static_cast<off_t>(offset + done));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false;
        }
        done += static_cast<std::size_t>(n);
    }
    return true;
}

[[nodiscard]] bool readBoundedRegularFile(const std::string& path, std::size_t maxBytes, std::string& outText)
{
    outText.clear();
    if (path.empty()) {
        return false;
    }
    ScopedFd sfd(::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
    if (sfd.fd < 0) {
        return false;
    }
    struct stat st{};
    if (::fstat(sfd.fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        return false;
    }
    const std::uint64_t fileSize = static_cast<std::uint64_t>(st.st_size);
    if (fileSize > static_cast<std::uint64_t>(maxBytes)) {
        return false;
    }
    outText.resize(static_cast<std::size_t>(fileSize));
    std::size_t done = 0;
    while (done < outText.size()) {
        const ssize_t n = ::read(sfd.fd, outText.data() + done, outText.size() - done);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            outText.clear();
            return false;
        }
        if (n == 0) {
            break;
        }
        done += static_cast<std::size_t>(n);
    }
    outText.resize(done);
    return !outText.empty();
}

[[nodiscard]] std::string_view trimAscii(std::string_view s) noexcept
{
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
        s.remove_suffix(1);
    }
    return s;
}

[[nodiscard]] bool isSafePathComponent(std::string_view name) noexcept
{
    if (name.empty() || name == "." || name == "..") {
        return false;
    }
    for (const char ch : name) {
        if (ch == '/' || ch == '\\' || ch == '\0') {
            return false;
        }
    }
    return true;
}

void pushUniquePath(std::vector<std::string>& roots, std::string p)
{
    while (p.size() > 1 && p.back() == '/') {
        p.pop_back();
    }
    if (p.empty()) {
        return;
    }
    if (std::find(roots.begin(), roots.end(), p) == roots.end()) {
        roots.push_back(std::move(p));
    }
}

[[nodiscard]] std::string expandLeadingTilde(std::string_view raw, const char* homeEnv)
{
    if (homeEnv && homeEnv[0] != '\0') {
        if (raw == "~") {
            return std::string(homeEnv);
        }
        if (raw.size() >= 2 && raw[0] == '~' && raw[1] == '/') {
            std::string out(homeEnv);
            out.append(raw.substr(1));
            return out;
        }
    }
    return std::string(raw);
}

[[nodiscard]] std::vector<std::string> iconSearchRoots()
{
    std::vector<std::string> roots;
    const char* const home = std::getenv("HOME");

    if (const char* xcursorPath = std::getenv("XCURSOR_PATH"); xcursorPath && xcursorPath[0] != '\0') {
        const std::string_view sv(xcursorPath);
        std::size_t pos = 0;
        while (pos <= sv.size()) {
            const std::size_t sep = sv.find(':', pos);
            const std::string_view part = (sep == std::string_view::npos) ? sv.substr(pos) : sv.substr(pos, sep - pos);
            if (!part.empty()) {
                pushUniquePath(roots, expandLeadingTilde(part, home));
            }
            if (sep == std::string_view::npos) {
                break;
            }
            pos = sep + 1;
        }
        return roots;
    }

    if (home && home[0] != '\0') {
        pushUniquePath(roots, std::string(home) + "/.icons");
    }
    if (const char* xdgDataHome = std::getenv("XDG_DATA_HOME"); xdgDataHome && xdgDataHome[0] != '\0') {
        pushUniquePath(roots, std::string(xdgDataHome) + "/icons");
    } else if (home && home[0] != '\0') {
        pushUniquePath(roots, std::string(home) + "/.local/share/icons");
    }
    if (const char* xdgDataDirs = std::getenv("XDG_DATA_DIRS"); xdgDataDirs && xdgDataDirs[0] != '\0') {
        const std::string_view dirs(xdgDataDirs);
        std::size_t pos = 0;
        while (pos <= dirs.size()) {
            const std::size_t sep = dirs.find(':', pos);
            const std::string_view part =
                (sep == std::string_view::npos) ? dirs.substr(pos) : dirs.substr(pos, sep - pos);
            if (!part.empty()) {
                pushUniquePath(roots, std::string(part) + "/icons");
            }
            if (sep == std::string_view::npos) {
                break;
            }
            pos = sep + 1;
        }
    } else {
        pushUniquePath(roots, "/usr/local/share/icons");
        pushUniquePath(roots, "/usr/share/icons");
    }
#ifdef PHOSPHOR_INSTALL_ICONDIR
    pushUniquePath(roots, PHOSPHOR_INSTALL_ICONDIR);
#endif
    pushUniquePath(roots, "/usr/local/share/icons");
    pushUniquePath(roots, "/usr/share/icons");
    pushUniquePath(roots, "/usr/share/pixmaps");
    return roots;
}

[[nodiscard]] std::vector<std::string> parseIndexThemeInherits(std::string_view content)
{
    std::vector<std::string> inherited;
    bool inIconThemeSection = false;
    std::size_t pos = 0;
    while (pos < content.size()) {
        const std::size_t nl = content.find('\n', pos);
        const std::size_t len = (nl == std::string_view::npos) ? (content.size() - pos) : (nl - pos);
        const std::string_view line = trimAscii(content.substr(pos, len));
        pos = (nl == std::string_view::npos) ? content.size() : (nl + 1);

        if (line.empty() || line.front() == '#' || line.front() == ';') {
            continue;
        }
        if (line.front() == '[' && line.back() == ']') {
            inIconThemeSection = (trimAscii(line.substr(1, line.size() - 2)) == "Icon Theme");
            continue;
        }
        if (!inIconThemeSection) {
            continue;
        }
        const std::size_t eq = line.find('=');
        if (eq == std::string_view::npos) {
            continue;
        }
        if (trimAscii(line.substr(0, eq)) != "Inherits") {
            continue;
        }
        const std::string_view rest = trimAscii(line.substr(eq + 1));
        std::size_t cur = 0;
        while (cur < rest.size()) {
            const std::size_t sep = rest.find_first_of(",;", cur);
            const std::size_t tokLen = (sep == std::string_view::npos) ? (rest.size() - cur) : (sep - cur);
            const std::string_view tok = trimAscii(rest.substr(cur, tokLen));
            if (isSafePathComponent(tok)) {
                inherited.emplace_back(tok);
            }
            cur = (sep == std::string_view::npos) ? rest.size() : (sep + 1);
        }
    }
    return inherited;
}

struct XcursorTocEntry
{
    std::uint32_t type = 0;
    std::uint32_t subtype = 0;
    std::uint32_t position = 0;
};

[[nodiscard]] std::int64_t absDiff64(std::uint32_t a, std::int32_t b) noexcept
{
    const std::int64_t diff = static_cast<std::int64_t>(a) - static_cast<std::int64_t>(b);
    return diff < 0 ? -diff : diff;
}

[[nodiscard]] bool chooseBestImageToc(std::span<const XcursorTocEntry> toc, std::int32_t nominalSize,
                                      std::vector<XcursorTocEntry>& outCandidates)
{
    outCandidates.clear();
    const std::int32_t wantSize = std::clamp(nominalSize, kMinCursorSize, kMaxCursorSize);
    bool haveBest = false;
    std::uint32_t bestSubtype = 0;
    std::int64_t bestDist = std::numeric_limits<std::int64_t>::max();
    for (const XcursorTocEntry& entry : toc) {
        if (entry.type != kXcursorImageType || entry.subtype == 0u) {
            continue;
        }
        const std::int64_t dist = absDiff64(entry.subtype, wantSize);
        if (!haveBest || dist < bestDist || (dist == bestDist && entry.subtype > bestSubtype)) {
            haveBest = true;
            bestDist = dist;
            bestSubtype = entry.subtype;
        }
    }
    if (!haveBest) {
        return false;
    }
    for (const XcursorTocEntry& entry : toc) {
        if (entry.type == kXcursorImageType && entry.subtype == bestSubtype) {
            outCandidates.push_back(entry);
        }
    }
    return !outCandidates.empty();
}

[[nodiscard]] bool validateImageChunkHeader(const std::uint8_t* hdr, std::uint32_t expectedSubtype,
                                            std::uint32_t& outChunkHeaderBytes, std::uint32_t& outW,
                                            std::uint32_t& outH, std::uint32_t& outXhot,
                                            std::uint32_t& outYhot) noexcept
{
    const std::uint32_t chunkHeader = readLe32(hdr + 0u);
    const std::uint32_t chunkType = readLe32(hdr + 4u);
    const std::uint32_t chunkSubtype = readLe32(hdr + 8u);
    const std::uint32_t chunkVersion = readLe32(hdr + 12u);
    const std::uint32_t w = readLe32(hdr + 16u);
    const std::uint32_t h = readLe32(hdr + 20u);
    const std::uint32_t xhot = readLe32(hdr + 24u);
    const std::uint32_t yhot = readLe32(hdr + 28u);

    if (chunkHeader < kXcursorImageHeaderMinBytes || chunkType != kXcursorImageType || chunkSubtype != expectedSubtype
        || chunkVersion < 1u) {
        return false;
    }
    if (w == 0u || h == 0u || w > static_cast<std::uint32_t>(kMaxCursorSize)
        || h > static_cast<std::uint32_t>(kMaxCursorSize)) {
        return false;
    }
    if (xhot > w || yhot > h) {
        return false;
    }
    outChunkHeaderBytes = chunkHeader;
    outW = w;
    outH = h;
    outXhot = xhot;
    outYhot = yhot;
    return true;
}

void convertXcursorArgbToRgbaPremul(const std::uint8_t* srcArgbLe, std::uint8_t* dstRgba,
                                    std::size_t pixelCount) noexcept
{
    for (std::size_t i = 0; i < pixelCount; ++i) {
        const std::uint32_t px = readLe32(srcArgbLe + i * 4u);
        dstRgba[i * 4u + 0u] = static_cast<std::uint8_t>((px >> 16u) & 0xFFu);
        dstRgba[i * 4u + 1u] = static_cast<std::uint8_t>((px >> 8u) & 0xFFu);
        dstRgba[i * 4u + 2u] = static_cast<std::uint8_t>(px & 0xFFu);
        dstRgba[i * 4u + 3u] = static_cast<std::uint8_t>((px >> 24u) & 0xFFu);
    }
}

// ── Antialiased SDF built-in cursor fallback rasterizer ──────────────────────

struct Vec2
{
    float x = 0.0f;
    float y = 0.0f;
};

[[nodiscard]] float sdPolygon(float px, float py, std::span<const Vec2> verts) noexcept
{
    const std::size_t n = verts.size();
    float d2 = (px - verts[0].x) * (px - verts[0].x) + (py - verts[0].y) * (py - verts[0].y);
    float s = 1.0f;
    for (std::size_t i = 0, j = n - 1; i < n; j = i++) {
        const float ex = verts[j].x - verts[i].x;
        const float ey = verts[j].y - verts[i].y;
        const float wx = px - verts[i].x;
        const float wy = py - verts[i].y;
        const float denom = ex * ex + ey * ey;
        const float t = (denom > 1e-8f) ? std::clamp((wx * ex + wy * ey) / denom, 0.0f, 1.0f) : 0.0f;
        const float bx = wx - ex * t;
        const float by = wy - ey * t;
        d2 = std::min(d2, bx * bx + by * by);

        const bool c0 = (py >= verts[i].y);
        const bool c1 = (py < verts[j].y);
        const bool c2 = (ex * wy > ey * wx);
        if ((c0 && c1 && c2) || (!c0 && !c1 && !c2)) {
            s = -s;
        }
    }
    return s * std::sqrt(d2);
}

[[nodiscard]] float sdSegment(float px, float py, float ax, float ay, float bx, float by) noexcept
{
    const float pax = px - ax;
    const float pay = py - ay;
    const float bax = bx - ax;
    const float bay = by - ay;
    const float denom = bax * bax + bay * bay;
    const float h = (denom > 1e-8f) ? std::clamp((pax * bax + pay * bay) / denom, 0.0f, 1.0f) : 0.0f;
    const float dx = pax - bax * h;
    const float dy = pay - bay * h;
    return std::sqrt(dx * dx + dy * dy);
}

[[nodiscard]] float smoothstepf(float edge0, float edge1, float x) noexcept
{
    if (std::abs(edge1 - edge0) < 1e-6f) {
        return (x < edge0) ? 0.0f : 1.0f;
    }
    const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

enum class FallbackGlyph : std::uint8_t {
    Arrow = 0,
    IBeam = 1,
    Crosshair = 2,
    ResizeH = 3,
    ResizeV = 4,
    ResizeDiagNesw = 5,
    ResizeDiagNwse = 6,
    MoveFourWay = 7,
};

[[nodiscard]] FallbackGlyph fallbackGlyphForShape(std::uint32_t shape) noexcept
{
    switch (shape) {
    case 9: // text
    case 10: // vertical_text
        return FallbackGlyph::IBeam;
    case 7: // cell
    case 8: // crosshair
        return FallbackGlyph::Crosshair;
    case 18: // e_resize
    case 25: // w_resize
    case 26: // ew_resize
    case 30: // col_resize
        return FallbackGlyph::ResizeH;
    case 19: // n_resize
    case 22: // s_resize
    case 27: // ns_resize
    case 31: // row_resize
        return FallbackGlyph::ResizeV;
    case 20: // ne_resize
    case 24: // sw_resize
    case 28: // nesw_resize
        return FallbackGlyph::ResizeDiagNesw;
    case 21: // nw_resize
    case 23: // se_resize
    case 29: // nwse_resize
        return FallbackGlyph::ResizeDiagNwse;
    case 13: // move
    case 32: // all_scroll
    case 36: // all_resize
        return FallbackGlyph::MoveFourWay;
    default:
        return FallbackGlyph::Arrow;
    }
}

[[nodiscard]] float evalFallbackSdf(FallbackGlyph glyph, float x, float y) noexcept
{
    switch (glyph) {
    case FallbackGlyph::Arrow: {
        static constexpr std::array<Vec2, 7> kArrow{{
            {3.5f, 2.0f},
            {3.5f, 19.2f},
            {7.8f, 15.2f},
            {10.7f, 21.4f},
            {13.2f, 20.2f},
            {10.3f, 14.2f},
            {15.8f, 14.2f},
        }};
        return sdPolygon(x, y, kArrow);
    }
    case FallbackGlyph::IBeam: {
        const float stem = sdSegment(x, y, 12.0f, 4.0f, 12.0f, 20.0f) - 0.85f;
        const float topBar = sdSegment(x, y, 8.2f, 4.0f, 15.8f, 4.0f) - 0.85f;
        const float botBar = sdSegment(x, y, 8.2f, 20.0f, 15.8f, 20.0f) - 0.85f;
        return std::min({stem, topBar, botBar});
    }
    case FallbackGlyph::Crosshair: {
        const float h = sdSegment(x, y, 4.0f, 12.0f, 20.0f, 12.0f) - 0.9f;
        const float v = sdSegment(x, y, 12.0f, 4.0f, 12.0f, 20.0f) - 0.9f;
        return std::min(h, v);
    }
    case FallbackGlyph::ResizeH: {
        static constexpr std::array<Vec2, 10> kHoriz{{
            {2.5f, 12.0f},
            {7.8f, 7.2f},
            {7.8f, 10.4f},
            {16.2f, 10.4f},
            {16.2f, 7.2f},
            {21.5f, 12.0f},
            {16.2f, 16.8f},
            {16.2f, 13.6f},
            {7.8f, 13.6f},
            {7.8f, 16.8f},
        }};
        return sdPolygon(x, y, kHoriz);
    }
    case FallbackGlyph::ResizeV:
        return evalFallbackSdf(FallbackGlyph::ResizeH, y, x);
    case FallbackGlyph::ResizeDiagNwse: {
        constexpr float kInvSqrt2 = 0.70710678f;
        const float dx = x - 12.0f;
        const float dy = y - 12.0f;
        const float rx = 12.0f + (dx + dy) * kInvSqrt2;
        const float ry = 12.0f + (-dx + dy) * kInvSqrt2;
        return evalFallbackSdf(FallbackGlyph::ResizeH, rx, ry);
    }
    case FallbackGlyph::ResizeDiagNesw:
        return evalFallbackSdf(FallbackGlyph::ResizeDiagNwse, 24.0f - x, y);
    case FallbackGlyph::MoveFourWay:
        return std::min(evalFallbackSdf(FallbackGlyph::ResizeH, x, y), evalFallbackSdf(FallbackGlyph::ResizeV, x, y));
    }
    return 100.0f;
}

[[nodiscard]] Vec2 fallbackHotspotRef(FallbackGlyph glyph) noexcept
{
    if (glyph == FallbackGlyph::Arrow) {
        return Vec2{3.5f, 2.0f};
    }
    return Vec2{12.0f, 12.0f};
}

} // namespace

std::string resolveEffectiveCursorTheme(std::string_view configuredTheme)
{
    const std::string_view trimmed = trimAscii(configuredTheme);
    if (!trimmed.empty() && isSafePathComponent(trimmed)) {
        return std::string(trimmed);
    }
    if (const char* envTheme = std::getenv("XCURSOR_THEME"); envTheme && envTheme[0] != '\0') {
        const std::string_view envTrimmed = trimAscii(envTheme);
        if (isSafePathComponent(envTrimmed)) {
            return std::string(envTrimmed);
        }
    }
    return std::string(kDefaultCursorTheme);
}

std::uint32_t normalizeCursorShape(std::uint32_t wpShape) noexcept
{
    if (wpShape < kMinCursorShape || wpShape > kMaxCursorShape) {
        return kMinCursorShape;
    }
    return wpShape;
}

std::vector<std::string_view> cursorShapeNames(std::uint32_t wpShape)
{
    switch (normalizeCursorShape(wpShape)) {
    case 1: // default
        return {"default", "left_ptr", "arrow", "top_left_arrow"};
    case 2: // context_menu
        return {"context-menu", "left_ptr"};
    case 3: // help
        return {"help", "question_arrow", "whats_this", "left_ptr_help"};
    case 4: // pointer
        return {"pointer", "hand2", "hand1", "pointing_hand"};
    case 5: // progress
        return {"progress", "left_ptr_watch", "half-busy"};
    case 6: // wait
        return {"wait", "watch"};
    case 7: // cell
        return {"cell", "plus", "crosshair"};
    case 8: // crosshair
        return {"crosshair", "cross", "tcross"};
    case 9: // text
        return {"text", "xterm", "ibeam"};
    case 10: // vertical_text
        return {"vertical-text", "xterm", "text"};
    case 11: // alias
        return {"alias", "dnd-link", "link"};
    case 12: // copy
        return {"copy", "dnd-copy", "plus"};
    case 13: // move
        return {"move", "fleur", "dnd-move", "size_all", "all-scroll"};
    case 14: // no_drop
        return {"no-drop", "dnd-no-drop", "forbidden", "not-allowed", "crossed_circle"};
    case 15: // not_allowed
        return {"not-allowed", "forbidden", "crossed_circle", "circle", "no-drop"};
    case 16: // grab
        return {"grab", "openhand", "hand1", "pointer"};
    case 17: // grabbing
        return {"grabbing", "closedhand", "dnd-none", "dnd-move", "move"};
    case 18: // e_resize
        return {"e-resize", "right_side", "ew-resize", "sb_h_double_arrow", "size_hor"};
    case 19: // n_resize
        return {"n-resize", "top_side", "ns-resize", "sb_v_double_arrow", "size_ver"};
    case 20: // ne_resize
        return {"ne-resize", "top_right_corner", "nesw-resize", "size_bdiag"};
    case 21: // nw_resize
        return {"nw-resize", "top_left_corner", "nwse-resize", "size_fdiag"};
    case 22: // s_resize
        return {"s-resize", "bottom_side", "ns-resize", "sb_v_double_arrow", "size_ver"};
    case 23: // se_resize
        return {"se-resize", "bottom_right_corner", "nwse-resize", "size_fdiag"};
    case 24: // sw_resize
        return {"sw-resize", "bottom_left_corner", "nesw-resize", "size_bdiag"};
    case 25: // w_resize
        return {"w-resize", "left_side", "ew-resize", "sb_h_double_arrow", "size_hor"};
    case 26: // ew_resize
        return {"ew-resize", "sb_h_double_arrow", "h_double_arrow", "size_hor", "col-resize"};
    case 27: // ns_resize
        return {"ns-resize", "sb_v_double_arrow", "v_double_arrow", "size_ver", "row-resize"};
    case 28: // nesw_resize
        return {"nesw-resize", "fd_double_arrow", "size_bdiag", "top_right_corner"};
    case 29: // nwse_resize
        return {"nwse-resize", "bd_double_arrow", "size_fdiag", "top_left_corner"};
    case 30: // col_resize
        return {"col-resize", "split_h", "sb_h_double_arrow", "ew-resize", "size_hor"};
    case 31: // row_resize
        return {"row-resize", "split_v", "sb_v_double_arrow", "ns-resize", "size_ver"};
    case 32: // all_scroll
        return {"all-scroll", "fleur", "size_all", "move"};
    case 33: // zoom_in
        return {"zoom-in", "default", "left_ptr"};
    case 34: // zoom_out
        return {"zoom-out", "default", "left_ptr"};
    case 35: // dnd_ask
        return {"dnd-ask", "question_arrow", "help", "default", "left_ptr"};
    case 36: // all_resize
        return {"all-resize", "fleur", "size_all", "move", "all-scroll"};
    default:
        return {"default", "left_ptr", "arrow", "top_left_arrow"};
    }
}

CursorBitmap parseXcursorBytes(const std::uint8_t* data, std::size_t size, std::int32_t nominalSize)
{
    if (!data || size < kXcursorFileHeaderMinBytes || readLe32(data) != kXcursorMagic) {
        return {};
    }
    const std::uint32_t headerSize = readLe32(data + 4u);
    const std::uint32_t ntoc = readLe32(data + 12u);
    if (headerSize < kXcursorFileHeaderMinBytes || headerSize > size || ntoc == 0u || ntoc > kMaxXcursorTocEntries) {
        return {};
    }
    const std::uint64_t tocBytes = static_cast<std::uint64_t>(ntoc) * static_cast<std::uint64_t>(kXcursorTocEntryBytes);
    const std::uint64_t tocEnd = static_cast<std::uint64_t>(headerSize) + tocBytes;
    if (tocEnd > static_cast<std::uint64_t>(size)) {
        return {};
    }

    std::vector<XcursorTocEntry> toc(ntoc);
    for (std::uint32_t i = 0; i < ntoc; ++i) {
        const std::uint8_t* const p =
            data + static_cast<std::size_t>(headerSize) + static_cast<std::size_t>(i) * kXcursorTocEntryBytes;
        toc[i].type = readLe32(p + 0u);
        toc[i].subtype = readLe32(p + 4u);
        toc[i].position = readLe32(p + 8u);
    }

    std::vector<XcursorTocEntry> candidates;
    if (!chooseBestImageToc(toc, nominalSize, candidates)) {
        return {};
    }

    for (const XcursorTocEntry& cand : candidates) {
        const std::uint64_t pos = cand.position;
        if (pos > static_cast<std::uint64_t>(size)
            || static_cast<std::uint64_t>(size) - pos < kXcursorImageHeaderMinBytes) {
            continue;
        }
        std::uint32_t chunkHeader = 0;
        std::uint32_t w = 0;
        std::uint32_t h = 0;
        std::uint32_t xhot = 0;
        std::uint32_t yhot = 0;
        if (!validateImageChunkHeader(data + pos, cand.subtype, chunkHeader, w, h, xhot, yhot)) {
            continue;
        }
        const std::uint64_t pixelStart = pos + static_cast<std::uint64_t>(chunkHeader);
        const std::uint64_t pixelCount = static_cast<std::uint64_t>(w) * static_cast<std::uint64_t>(h);
        const std::uint64_t pixelBytes = pixelCount * 4ULL;
        if (pixelStart > static_cast<std::uint64_t>(size)
            || static_cast<std::uint64_t>(size) - pixelStart < pixelBytes) {
            continue;
        }

        CursorBitmap out;
        out.width = static_cast<std::int32_t>(w);
        out.height = static_cast<std::int32_t>(h);
        out.hotspotX = static_cast<std::int32_t>(xhot);
        out.hotspotY = static_cast<std::int32_t>(yhot);
        out.nominalSize = cand.subtype;
        out.fromXCursor = true;
        out.rgbaPixels.resize(static_cast<std::size_t>(pixelBytes));
        convertXcursorArgbToRgbaPremul(data + pixelStart, out.rgbaPixels.data(), static_cast<std::size_t>(pixelCount));
        return out;
    }
    return {};
}

CursorBitmap loadXcursorFile(const std::string& path, std::int32_t nominalSize)
{
    if (path.empty()) {
        return {};
    }
    ScopedFd sfd(::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
    if (sfd.fd < 0) {
        return {};
    }
    struct stat st{};
    if (::fstat(sfd.fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
        return {};
    }
    const std::uint64_t fileSize = static_cast<std::uint64_t>(st.st_size);
    if (fileSize < kXcursorFileHeaderMinBytes || fileSize > kMaxCursorFileBytes) {
        return {};
    }

    std::array<std::uint8_t, kXcursorFileHeaderMinBytes> fileHdr{};
    if (!preadExact(sfd.fd, fileHdr.data(), fileHdr.size(), 0)) {
        return {};
    }
    if (readLe32(fileHdr.data() + 0u) != kXcursorMagic) {
        return {};
    }
    const std::uint32_t headerSize = readLe32(fileHdr.data() + 4u);
    const std::uint32_t ntoc = readLe32(fileHdr.data() + 12u);
    if (headerSize < kXcursorFileHeaderMinBytes || ntoc == 0u || ntoc > kMaxXcursorTocEntries) {
        return {};
    }
    const std::uint64_t tocBytes = static_cast<std::uint64_t>(ntoc) * static_cast<std::uint64_t>(kXcursorTocEntryBytes);
    if (static_cast<std::uint64_t>(headerSize) > fileSize
        || fileSize - static_cast<std::uint64_t>(headerSize) < tocBytes) {
        return {};
    }

    std::vector<std::uint8_t> tocRaw(static_cast<std::size_t>(tocBytes));
    if (!preadExact(sfd.fd, tocRaw.data(), tocRaw.size(), headerSize)) {
        return {};
    }
    std::vector<XcursorTocEntry> toc(ntoc);
    for (std::uint32_t i = 0; i < ntoc; ++i) {
        const std::uint8_t* const p = tocRaw.data() + static_cast<std::size_t>(i) * kXcursorTocEntryBytes;
        toc[i].type = readLe32(p + 0u);
        toc[i].subtype = readLe32(p + 4u);
        toc[i].position = readLe32(p + 8u);
    }

    std::vector<XcursorTocEntry> candidates;
    if (!chooseBestImageToc(toc, nominalSize, candidates)) {
        return {};
    }

    std::vector<std::uint8_t> pixelScratch;
    for (const XcursorTocEntry& cand : candidates) {
        const std::uint64_t pos = cand.position;
        if (pos > fileSize || fileSize - pos < kXcursorImageHeaderMinBytes) {
            continue;
        }
        std::array<std::uint8_t, kXcursorImageHeaderMinBytes> chunkHdr{};
        if (!preadExact(sfd.fd, chunkHdr.data(), chunkHdr.size(), pos)) {
            continue;
        }
        std::uint32_t chunkHeader = 0;
        std::uint32_t w = 0;
        std::uint32_t h = 0;
        std::uint32_t xhot = 0;
        std::uint32_t yhot = 0;
        if (!validateImageChunkHeader(chunkHdr.data(), cand.subtype, chunkHeader, w, h, xhot, yhot)) {
            continue;
        }
        const std::uint64_t pixelStart = pos + static_cast<std::uint64_t>(chunkHeader);
        const std::uint64_t pixelCount = static_cast<std::uint64_t>(w) * static_cast<std::uint64_t>(h);
        const std::uint64_t pixelBytes = pixelCount * 4ULL;
        if (pixelStart > fileSize || fileSize - pixelStart < pixelBytes) {
            continue;
        }
        pixelScratch.resize(static_cast<std::size_t>(pixelBytes));
        if (!preadExact(sfd.fd, pixelScratch.data(), pixelScratch.size(), pixelStart)) {
            continue;
        }
        CursorBitmap out;
        out.width = static_cast<std::int32_t>(w);
        out.height = static_cast<std::int32_t>(h);
        out.hotspotX = static_cast<std::int32_t>(xhot);
        out.hotspotY = static_cast<std::int32_t>(yhot);
        out.nominalSize = cand.subtype;
        out.fromXCursor = true;
        out.rgbaPixels.resize(static_cast<std::size_t>(pixelBytes));
        convertXcursorArgbToRgbaPremul(pixelScratch.data(), out.rgbaPixels.data(),
                                       static_cast<std::size_t>(pixelCount));
        return out;
    }
    return {};
}

CursorBitmap rasterizeFallbackCursor(std::uint32_t wpShape, std::int32_t pixelSize, std::uint64_t contentSerial)
{
    const std::uint32_t normShape = normalizeCursorShape(wpShape);
    const std::int32_t pixSize = std::clamp(pixelSize, kMinCursorSize, kMaxCursorSize);
    const FallbackGlyph glyph = fallbackGlyphForShape(normShape);
    const Vec2 hotRef = fallbackHotspotRef(glyph);
    const float unit = static_cast<float>(pixSize) / 24.0f;

    CursorBitmap out;
    out.width = pixSize;
    out.height = pixSize;
    out.hotspotX = std::clamp<std::int32_t>(static_cast<std::int32_t>(std::lround(hotRef.x * unit)), 0, pixSize);
    out.hotspotY = std::clamp<std::int32_t>(static_cast<std::int32_t>(std::lround(hotRef.y * unit)), 0, pixSize);
    out.nominalSize = static_cast<std::uint32_t>(pixSize);
    out.contentSerial = contentSerial;
    out.fromXCursor = false;
    out.rgbaPixels.resize(static_cast<std::size_t>(pixSize) * static_cast<std::size_t>(pixSize) * 4u);

    constexpr int kSubSamples = 4;
    constexpr float kInvSub = 1.0f / static_cast<float>(kSubSamples);
    constexpr float kInvTotalSamples = 1.0f / static_cast<float>(kSubSamples * kSubSamples);
    constexpr float kOutlineWidthRef = 1.45f;
    constexpr float kOutlineR = 0.08f;
    constexpr float kOutlineG = 0.09f;
    constexpr float kOutlineB = 0.12f;

    for (std::int32_t py = 0; py < pixSize; ++py) {
        std::uint8_t* const row =
            out.rgbaPixels.data() + static_cast<std::size_t>(py) * static_cast<std::size_t>(pixSize) * 4u;
        for (std::int32_t px = 0; px < pixSize; ++px) {
            float accR = 0.0f;
            float accG = 0.0f;
            float accB = 0.0f;
            float accA = 0.0f;
            for (int sy = 0; sy < kSubSamples; ++sy) {
                const float refY = (static_cast<float>(py) + (static_cast<float>(sy) + 0.5f) * kInvSub) / unit;
                for (int sx = 0; sx < kSubSamples; ++sx) {
                    const float refX = (static_cast<float>(px) + (static_cast<float>(sx) + 0.5f) * kInvSub) / unit;
                    const float d = evalFallbackSdf(glyph, refX, refY);
                    const float dShadow = evalFallbackSdf(glyph, refX - 0.65f, refY - 1.05f);

                    const float shadowA = 0.25f * smoothstepf(1.75f, 0.35f, dShadow);
                    float r = 0.0f;
                    float g = 0.0f;
                    float b = 0.0f;
                    float a = shadowA;

                    if (d <= kOutlineWidthRef) {
                        r = kOutlineR;
                        g = kOutlineG;
                        b = kOutlineB;
                        a = 1.0f;
                    }
                    if (d <= 0.0f) {
                        r = 1.0f;
                        g = 1.0f;
                        b = 1.0f;
                        a = 1.0f;
                    }
                    accR += r;
                    accG += g;
                    accB += b;
                    accA += a;
                }
            }
            const auto aByte =
                static_cast<std::uint8_t>(std::lround(std::clamp(accA * kInvTotalSamples, 0.0f, 1.0f) * 255.0f));
            const auto rByte = static_cast<std::uint8_t>(std::min<int>(
                aByte, static_cast<int>(std::lround(std::clamp(accR * kInvTotalSamples, 0.0f, 1.0f) * 255.0f))));
            const auto gByte = static_cast<std::uint8_t>(std::min<int>(
                aByte, static_cast<int>(std::lround(std::clamp(accG * kInvTotalSamples, 0.0f, 1.0f) * 255.0f))));
            const auto bByte = static_cast<std::uint8_t>(std::min<int>(
                aByte, static_cast<int>(std::lround(std::clamp(accB * kInvTotalSamples, 0.0f, 1.0f) * 255.0f))));
            row[static_cast<std::size_t>(px) * 4u + 0u] = rByte;
            row[static_cast<std::size_t>(px) * 4u + 1u] = gByte;
            row[static_cast<std::size_t>(px) * 4u + 2u] = bByte;
            row[static_cast<std::size_t>(px) * 4u + 3u] = aByte;
        }
    }
    return out;
}

void copyOrScaleRgbaPremul(const std::uint8_t* srcRgba, std::int32_t srcW, std::int32_t srcH, std::uint8_t* dstRgba,
                           std::int32_t dstW, std::int32_t dstH, std::int32_t dstStride) noexcept
{
    if (!srcRgba || !dstRgba || srcW <= 0 || srcH <= 0 || dstW <= 0 || dstH <= 0
        || static_cast<std::int64_t>(dstStride) < static_cast<std::int64_t>(dstW) * 4) {
        return;
    }
    if (srcW == dstW && srcH == dstH) {
        const std::size_t rowBytes = static_cast<std::size_t>(dstW) * 4u;
        for (std::int32_t y = 0; y < dstH; ++y) {
            const std::uint8_t* const sRow = srcRgba + static_cast<std::size_t>(y) * rowBytes;
            std::uint8_t* const dRow = dstRgba + static_cast<std::size_t>(y) * static_cast<std::size_t>(dstStride);
            std::memcpy(dRow, sRow, rowBytes);
        }
        return;
    }

    const float scaleX = static_cast<float>(srcW) / static_cast<float>(dstW);
    const float scaleY = static_cast<float>(srcH) / static_cast<float>(dstH);
    for (std::int32_t y = 0; y < dstH; ++y) {
        const float fy = (static_cast<float>(y) + 0.5f) * scaleY - 0.5f;
        const std::int32_t y0 = std::clamp<std::int32_t>(static_cast<std::int32_t>(std::floor(fy)), 0, srcH - 1);
        const std::int32_t y1 = std::min<std::int32_t>(y0 + 1, srcH - 1);
        const float wy = std::clamp(fy - static_cast<float>(y0), 0.0f, 1.0f);
        std::uint8_t* const dRow = dstRgba + static_cast<std::size_t>(y) * static_cast<std::size_t>(dstStride);
        const std::uint8_t* const sRow0 = srcRgba + static_cast<std::size_t>(y0) * static_cast<std::size_t>(srcW) * 4u;
        const std::uint8_t* const sRow1 = srcRgba + static_cast<std::size_t>(y1) * static_cast<std::size_t>(srcW) * 4u;

        for (std::int32_t x = 0; x < dstW; ++x) {
            const float fx = (static_cast<float>(x) + 0.5f) * scaleX - 0.5f;
            const std::int32_t x0 = std::clamp<std::int32_t>(static_cast<std::int32_t>(std::floor(fx)), 0, srcW - 1);
            const std::int32_t x1 = std::min<std::int32_t>(x0 + 1, srcW - 1);
            const float wx = std::clamp(fx - static_cast<float>(x0), 0.0f, 1.0f);

            const std::uint8_t* const p00 = sRow0 + static_cast<std::size_t>(x0) * 4u;
            const std::uint8_t* const p10 = sRow0 + static_cast<std::size_t>(x1) * 4u;
            const std::uint8_t* const p01 = sRow1 + static_cast<std::size_t>(x0) * 4u;
            const std::uint8_t* const p11 = sRow1 + static_cast<std::size_t>(x1) * 4u;

            for (std::size_t c = 0; c < 4u; ++c) {
                const float top = static_cast<float>(p00[c]) * (1.0f - wx) + static_cast<float>(p10[c]) * wx;
                const float bot = static_cast<float>(p01[c]) * (1.0f - wx) + static_cast<float>(p11[c]) * wx;
                const float val = top * (1.0f - wy) + bot * wy;
                dRow[static_cast<std::size_t>(x) * 4u + c] =
                    static_cast<std::uint8_t>(std::lround(std::clamp(val, 0.0f, 255.0f)));
            }
        }
    }
}

std::vector<std::string> discoverCursorThemes()
{
    std::set<std::string> found;
    const auto roots = iconSearchRoots();
    for (const auto& rootStr : roots) {
        const std::filesystem::path root(rootStr);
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
    m_xcursorCache.clear();
    m_fallbackCache.clear();
}

void CursorThemeCache::setSearchPathsOverride(std::vector<std::string> paths)
{
    m_searchPathsOverride.clear();
    m_searchPathsOverride.reserve(paths.size());
    for (auto& p : paths) {
        pushUniquePath(m_searchPathsOverride, std::move(p));
    }
    m_hasSearchPathsOverride = true;
    clear();
}

void CursorThemeCache::clearSearchPathsOverride()
{
    m_searchPathsOverride.clear();
    m_hasSearchPathsOverride = false;
    clear();
}

CursorBitmap CursorThemeCache::loadFromDisk(std::string_view theme, std::int32_t clampedSize,
                                            std::uint32_t normShape) const
{
    const std::vector<std::string> roots = m_hasSearchPathsOverride ? m_searchPathsOverride : iconSearchRoots();
    if (roots.empty()) {
        return {};
    }

    const std::string requestedTheme = resolveEffectiveCursorTheme(theme);

    // Build ordered list of themes: requested theme + its Inherits= chain first,
    // then global fallbacks ("Phosphor", "default" + its Inherits=, "breeze_cursors", "Adwaita").
    std::vector<std::string> orderedThemes;
    std::unordered_set<std::string> visited;
    std::deque<std::pair<std::string, std::size_t>> queue;

    auto enqueueTheme = [&](std::string_view name, std::size_t depth) {
        if (depth > kMaxInheritanceDepth || visited.size() >= kMaxVisitedThemes || !isSafePathComponent(name)) {
            return;
        }
        std::string s(name);
        if (visited.insert(s).second) {
            queue.emplace_back(std::move(s), depth);
        }
    };

    auto expandRoot = [&](std::string_view rootTheme) {
        enqueueTheme(rootTheme, 0);
        std::string idxText;
        while (!queue.empty()) {
            auto [curTheme, depth] = std::move(queue.front());
            queue.pop_front();
            orderedThemes.push_back(curTheme);

            for (const std::string& root : roots) {
                const std::string idxPath = root + "/" + curTheme + "/index.theme";
                if (!readBoundedRegularFile(idxPath, kMaxIndexThemeBytes, idxText)) {
                    continue;
                }
                for (const std::string& parent : parseIndexThemeInherits(idxText)) {
                    enqueueTheme(parent, depth + 1);
                }
            }
        }
    };

    if (!requestedTheme.empty()) {
        expandRoot(requestedTheme);
    }
    static constexpr std::array<std::string_view, 4> kGlobalFallbacks{kDefaultCursorTheme, "default", "breeze_cursors",
                                                                      "Adwaita"};
    for (const std::string_view fb : kGlobalFallbacks) {
        expandRoot(fb);
    }

    const std::vector<std::string_view> names = cursorShapeNames(normShape);
    for (const std::string& curTheme : orderedThemes) {
        for (const std::string& root : roots) {
            const std::string cursorsPrefix = root + "/" + curTheme + "/cursors/";
            for (const std::string_view shapeName : names) {
                if (!isSafePathComponent(shapeName)) {
                    continue;
                }
                std::string candidate;
                candidate.reserve(cursorsPrefix.size() + shapeName.size());
                candidate.append(cursorsPrefix);
                candidate.append(shapeName);
                CursorBitmap loaded = loadXcursorFile(candidate, clampedSize);
                if (loaded.isValid()) {
                    return loaded;
                }
            }
        }
    }
    return {};
}

void CursorThemeCache::evictOldestEntry(std::unordered_map<CacheKey, CachedEntry, CacheKeyHash>& cache) noexcept
{
    if (cache.empty()) {
        return;
    }
    auto oldest = cache.begin();
    for (auto it = std::next(cache.begin()); it != cache.end(); ++it) {
        if (it->second.lastUsedTick < oldest->second.lastUsedTick) {
            oldest = it;
        }
    }
    cache.erase(oldest);
}

const CursorBitmap* CursorThemeCache::resolve(std::string_view theme, std::int32_t nominalSize, std::uint32_t wpShape)
{
    const std::int32_t clampedSize = std::clamp(nominalSize, kMinCursorSize, kMaxCursorSize);
    const std::uint32_t normShape = normalizeCursorShape(wpShape);
    CacheKey key{resolveEffectiveCursorTheme(theme), clampedSize, normShape};
    if (const auto it = m_xcursorCache.find(key); it != m_xcursorCache.end()) {
        it->second.lastUsedTick = ++m_lruTick;
        return it->second.bitmap.isValid() ? &it->second.bitmap : nullptr;
    }

    if (m_xcursorCache.size() >= kMaxCacheEntries) {
        evictOldestEntry(m_xcursorCache);
    }

    CursorBitmap loaded = loadFromDisk(key.theme, clampedSize, normShape);
    if (loaded.isValid()) {
        loaded.contentSerial = nextCursorBitmapSerial();
    }
    CachedEntry entry{std::move(loaded), ++m_lruTick};
    auto [it, _] = m_xcursorCache.emplace(std::move(key), std::move(entry));
    return it->second.bitmap.isValid() ? &it->second.bitmap : nullptr;
}

const CursorBitmap& CursorThemeCache::resolveOrFallback(std::string_view theme, std::int32_t nominalSize,
                                                        std::uint32_t wpShape)
{
    if (const CursorBitmap* const xcur = resolve(theme, nominalSize, wpShape); xcur && xcur->isValid()) {
        return *xcur;
    }

    const std::int32_t clampedSize = std::clamp(nominalSize, kMinCursorSize, kMaxCursorSize);
    const std::uint32_t normShape = normalizeCursorShape(wpShape);
    CacheKey fbKey{std::string{}, clampedSize, normShape};
    if (const auto it = m_fallbackCache.find(fbKey); it != m_fallbackCache.end()) {
        it->second.lastUsedTick = ++m_lruTick;
        return it->second.bitmap;
    }

    if (m_fallbackCache.size() >= kMaxCacheEntries) {
        evictOldestEntry(m_fallbackCache);
    }

    CursorBitmap fb = rasterizeFallbackCursor(normShape, clampedSize, nextCursorBitmapSerial());
    CachedEntry entry{std::move(fb), ++m_lruTick};
    auto [it, _] = m_fallbackCache.emplace(std::move(fbKey), std::move(entry));
    return it->second.bitmap;
}

} // namespace Phosphor
