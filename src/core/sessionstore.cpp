// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <core/SessionStore.h>

#include <fcntl.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <iomanip>
#include <limits>
#include <locale>
#include <random>
#include <sstream>
#include <utility>
#include <vector>

namespace Phosphor {

namespace {

void writeJsonString(std::ostringstream& os, std::string_view s)
{
    os.put('"');
    for (const unsigned char uc : s) {
        switch (uc) {
        case '"':
            os << "\\\"";
            break;
        case '\\':
            os << "\\\\";
            break;
        case '\b':
            os << "\\b";
            break;
        case '\f':
            os << "\\f";
            break;
        case '\n':
            os << "\\n";
            break;
        case '\r':
            os << "\\r";
            break;
        case '\t':
            os << "\\t";
            break;
        default:
            if (uc < 0x20) {
                os << "\\u00" << std::hex << std::setw(2) << std::setfill('0') << static_cast<unsigned>(uc) << std::dec;
            } else {
                os.put(static_cast<char>(uc));
            }
            break;
        }
    }
    os.put('"');
}

void appendUtf8Codepoint(std::string& out, std::uint32_t cp)
{
    if (cp < 0x80u) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800u) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp < 0x10000u) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0x10FFFFu) {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

class JsonCursor
{
public:
    explicit JsonCursor(std::string_view input) noexcept
        : m_s(input)
    {
    }

    void skipWs() noexcept
    {
        while (m_pos < m_s.size()) {
            const char c = m_s[m_pos];
            if (c != ' ' && c != '\t' && c != '\n' && c != '\r') {
                break;
            }
            ++m_pos;
        }
    }

    [[nodiscard]] bool eof() const noexcept
    {
        return m_pos >= m_s.size();
    }

    [[nodiscard]] char peek() noexcept
    {
        skipWs();
        return m_pos < m_s.size() ? m_s[m_pos] : '\0';
    }

    bool consume(char expected) noexcept
    {
        skipWs();
        if (m_pos < m_s.size() && m_s[m_pos] == expected) {
            ++m_pos;
            return true;
        }
        return false;
    }

    bool parseHex4(std::uint32_t& out) noexcept
    {
        if (m_pos + 4 > m_s.size()) {
            return false;
        }
        std::uint32_t code = 0;
        for (int i = 0; i < 4; ++i) {
            const char h = m_s[m_pos++];
            code <<= 4;
            if (h >= '0' && h <= '9') {
                code |= static_cast<std::uint32_t>(h - '0');
            } else if (h >= 'a' && h <= 'f') {
                code |= static_cast<std::uint32_t>(h - 'a' + 10);
            } else if (h >= 'A' && h <= 'F') {
                code |= static_cast<std::uint32_t>(h - 'A' + 10);
            } else {
                return false;
            }
        }
        out = code;
        return true;
    }

    bool parseString(std::string& out)
    {
        skipWs();
        if (m_pos >= m_s.size() || m_s[m_pos] != '"') {
            return false;
        }
        ++m_pos;
        out.clear();
        while (m_pos < m_s.size()) {
            const unsigned char raw = static_cast<unsigned char>(m_s[m_pos++]);
            if (raw == '"') {
                return true;
            }
            if (raw < 0x20u) {
                return false;
            }
            if (raw == '\\') {
                if (m_pos >= m_s.size()) {
                    return false;
                }
                const char esc = m_s[m_pos++];
                switch (esc) {
                case '"':
                    out.push_back('"');
                    break;
                case '\\':
                    out.push_back('\\');
                    break;
                case '/':
                    out.push_back('/');
                    break;
                case 'b':
                    out.push_back('\b');
                    break;
                case 'f':
                    out.push_back('\f');
                    break;
                case 'n':
                    out.push_back('\n');
                    break;
                case 'r':
                    out.push_back('\r');
                    break;
                case 't':
                    out.push_back('\t');
                    break;
                case 'u': {
                    std::uint32_t code = 0;
                    if (!parseHex4(code)) {
                        return false;
                    }
                    if (code >= 0xD800u && code <= 0xDBFFu) {
                        if (m_pos + 2 > m_s.size() || m_s[m_pos] != '\\' || m_s[m_pos + 1] != 'u') {
                            return false;
                        }
                        m_pos += 2;
                        std::uint32_t low = 0;
                        if (!parseHex4(low) || low < 0xDC00u || low > 0xDFFFu) {
                            return false;
                        }
                        const std::uint32_t cp = 0x10000u + (((code - 0xD800u) << 10) | (low - 0xDC00u));
                        appendUtf8Codepoint(out, cp);
                    } else if (code >= 0xDC00u && code <= 0xDFFFu) {
                        return false;
                    } else {
                        appendUtf8Codepoint(out, code);
                    }
                    break;
                }
                default:
                    return false;
                }
            } else {
                out.push_back(static_cast<char>(raw));
            }
        }
        return false;
    }

    bool parseBool(bool& out) noexcept
    {
        skipWs();
        if (m_s.substr(m_pos, 4) == "true") {
            m_pos += 4;
            out = true;
            return true;
        }
        if (m_s.substr(m_pos, 5) == "false") {
            m_pos += 5;
            out = false;
            return true;
        }
        return false;
    }

    bool parseInt64(std::int64_t& out) noexcept
    {
        skipWs();
        if (m_pos >= m_s.size()) {
            return false;
        }
        const std::size_t start = m_pos;
        if (m_s[m_pos] == '-') {
            ++m_pos;
        }
        bool anyDigit = false;
        while (m_pos < m_s.size() && std::isdigit(static_cast<unsigned char>(m_s[m_pos]))) {
            ++m_pos;
            anyDigit = true;
        }
        if (!anyDigit) {
            return false;
        }
        std::int64_t val = 0;
        const char* const first = m_s.data() + start;
        const char* const last = m_s.data() + m_pos;
        const auto [ptr, ec] = std::from_chars(first, last, val);
        if (ec != std::errc{} || ptr != last) {
            return false;
        }
        out = val;
        return true;
    }

    bool parseInt32(std::int32_t& out) noexcept
    {
        std::int64_t v = 0;
        if (!parseInt64(v) || v < std::numeric_limits<std::int32_t>::min()
            || v > std::numeric_limits<std::int32_t>::max()) {
            return false;
        }
        out = static_cast<std::int32_t>(v);
        return true;
    }

    bool parseUint32(std::uint32_t& out) noexcept
    {
        std::int64_t v = 0;
        if (!parseInt64(v) || v < 0 || v > std::numeric_limits<std::uint32_t>::max()) {
            return false;
        }
        out = static_cast<std::uint32_t>(v);
        return true;
    }

    bool skipNumber() noexcept
    {
        skipWs();
        if (m_pos >= m_s.size()) {
            return false;
        }
        if (m_s[m_pos] == '-') {
            ++m_pos;
        }
        bool anyDigit = false;
        while (m_pos < m_s.size() && std::isdigit(static_cast<unsigned char>(m_s[m_pos]))) {
            ++m_pos;
            anyDigit = true;
        }
        if (m_pos < m_s.size() && m_s[m_pos] == '.') {
            ++m_pos;
            bool fracDigit = false;
            while (m_pos < m_s.size() && std::isdigit(static_cast<unsigned char>(m_s[m_pos]))) {
                ++m_pos;
                fracDigit = true;
            }
            if (!fracDigit) {
                return false;
            }
        }
        if (m_pos < m_s.size() && (m_s[m_pos] == 'e' || m_s[m_pos] == 'E')) {
            ++m_pos;
            if (m_pos < m_s.size() && (m_s[m_pos] == '+' || m_s[m_pos] == '-')) {
                ++m_pos;
            }
            bool expDigit = false;
            while (m_pos < m_s.size() && std::isdigit(static_cast<unsigned char>(m_s[m_pos]))) {
                ++m_pos;
                expDigit = true;
            }
            if (!expDigit) {
                return false;
            }
        }
        return anyDigit;
    }

    bool skipValue(int depth = 0)
    {
        if (depth > 32) {
            return false;
        }
        const char c = peek();
        if (c == '"') {
            std::string tmp;
            return parseString(tmp);
        }
        if (c == '{') {
            consume('{');
            if (consume('}')) {
                return true;
            }
            while (true) {
                std::string k;
                if (!parseString(k) || !consume(':') || !skipValue(depth + 1)) {
                    return false;
                }
                if (consume(',')) {
                    continue;
                }
                return consume('}');
            }
        }
        if (c == '[') {
            consume('[');
            if (consume(']')) {
                return true;
            }
            while (true) {
                if (!skipValue(depth + 1)) {
                    return false;
                }
                if (consume(',')) {
                    continue;
                }
                return consume(']');
            }
        }
        if (c == 't' || c == 'f') {
            bool b = false;
            return parseBool(b);
        }
        if (c == 'n') {
            if (m_s.substr(m_pos, 4) == "null") {
                m_pos += 4;
                return true;
            }
            return false;
        }
        return skipNumber();
    }

private:
    std::string_view m_s;
    std::size_t m_pos = 0;
};

bool parseGeometryObject(JsonCursor& cur, RectI& outRect)
{
    if (!cur.consume('{')) {
        return false;
    }
    RectI rect{};
    bool hasW = false;
    bool hasH = false;
    if (!cur.consume('}')) {
        while (true) {
            std::string key;
            if (!cur.parseString(key) || !cur.consume(':')) {
                return false;
            }
            if (key == "x") {
                if (!cur.parseInt32(rect.x)) {
                    return false;
                }
            } else if (key == "y") {
                if (!cur.parseInt32(rect.y)) {
                    return false;
                }
            } else if (key == "width") {
                if (!cur.parseInt32(rect.width)) {
                    return false;
                }
                hasW = true;
            } else if (key == "height") {
                if (!cur.parseInt32(rect.height)) {
                    return false;
                }
                hasH = true;
            } else if (!cur.skipValue()) {
                return false;
            }

            if (cur.consume(',')) {
                continue;
            }
            if (!cur.consume('}')) {
                return false;
            }
            break;
        }
    }
    if (hasW && hasH && rect.width > 0 && rect.height > 0) {
        outRect = rect;
        return true;
    }
    outRect = RectI{};
    return true;
}

bool parseToplevelRecord(JsonCursor& cur, ToplevelSessionRecord& outRecord)
{
    if (!cur.consume('{')) {
        return false;
    }
    ToplevelSessionRecord rec{};
    if (!cur.consume('}')) {
        while (true) {
            std::string key;
            if (!cur.parseString(key) || !cur.consume(':')) {
                return false;
            }
            if (key == "outputName") {
                if (!cur.parseString(rec.outputName)) {
                    return false;
                }
                if (rec.outputName.size() > SessionStore::kMaxOutputNameBytes) {
                    rec.outputName.clear();
                }
            } else if (key == "workspaceUuid") {
                if (!cur.parseString(rec.workspaceUuid)) {
                    return false;
                }
                if (rec.workspaceUuid.size() > SessionStore::kMaxWorkspaceUuidBytes) {
                    rec.workspaceUuid.clear();
                }
            } else if (key == "workspaceNumber") {
                if (!cur.parseUint32(rec.workspaceNumber)) {
                    return false;
                }
            } else if (key == "geometry") {
                if (cur.peek() == 'n') {
                    if (!cur.skipValue()) {
                        return false;
                    }
                    rec.hasGeometry = false;
                    rec.geometry = RectI{};
                } else {
                    RectI geom{};
                    if (!parseGeometryObject(cur, geom)) {
                        return false;
                    }
                    rec.geometry = geom;
                    rec.hasGeometry = !geom.isEmpty();
                }
            } else if (key == "floating") {
                if (!cur.parseBool(rec.floating)) {
                    return false;
                }
                rec.hasFloating = true;
            } else if (key == "maximized") {
                if (!cur.parseBool(rec.maximized)) {
                    return false;
                }
            } else if (key == "fullscreen") {
                if (!cur.parseBool(rec.fullscreen)) {
                    return false;
                }
            } else if (key == "minimized") {
                if (!cur.parseBool(rec.minimized)) {
                    return false;
                }
            } else if (key == "tiled") {
                if (!cur.parseBool(rec.tiled)) {
                    return false;
                }
            } else if (key == "lastUsedEpochSec") {
                if (!cur.parseInt64(rec.lastUsedEpochSec)) {
                    return false;
                }
            } else if (!cur.skipValue()) {
                return false;
            }

            if (cur.consume(',')) {
                continue;
            }
            if (!cur.consume('}')) {
                return false;
            }
            break;
        }
    }
    outRecord = std::move(rec);
    return true;
}

bool parseSessionEntry(JsonCursor& cur, std::string_view sessionId, SessionEntry& outEntry)
{
    if (!cur.consume('{')) {
        return false;
    }
    SessionEntry entry{};
    entry.sessionId = std::string(sessionId);
    if (!cur.consume('}')) {
        while (true) {
            std::string key;
            if (!cur.parseString(key) || !cur.consume(':')) {
                return false;
            }
            if (key == "lastUsedEpochSec") {
                if (!cur.parseInt64(entry.lastUsedEpochSec)) {
                    return false;
                }
            } else if (key == "toplevels") {
                if (!cur.consume('{')) {
                    return false;
                }
                if (!cur.consume('}')) {
                    while (true) {
                        std::string tlName;
                        if (!cur.parseString(tlName) || !cur.consume(':')) {
                            return false;
                        }
                        ToplevelSessionRecord rec{};
                        if (!parseToplevelRecord(cur, rec)) {
                            return false;
                        }
                        if (SessionStore::isValidIdentifier(tlName, SessionStore::kMaxToplevelNameBytes)
                            && (entry.toplevels.contains(tlName)
                                || entry.toplevels.size() < SessionStore::kMaxToplevelsPerSession)) {
                            entry.toplevels.insert_or_assign(std::move(tlName), std::move(rec));
                        }
                        if (cur.consume(',')) {
                            continue;
                        }
                        if (!cur.consume('}')) {
                            return false;
                        }
                        break;
                    }
                }
            } else if (!cur.skipValue()) {
                return false;
            }

            if (cur.consume(',')) {
                continue;
            }
            if (!cur.consume('}')) {
                return false;
            }
            break;
        }
    }
    outEntry = std::move(entry);
    return true;
}

void fillRandomBytes(std::array<std::uint8_t, 16>& bytes) noexcept
{
    std::size_t filled = 0;
    while (filled < bytes.size()) {
        const ssize_t n = ::getrandom(bytes.data() + filled, bytes.size() - filled, 0);
        if (n > 0) {
            filled += static_cast<std::size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        break;
    }
    if (filled < bytes.size()) {
        static std::atomic<std::uint64_t> fallbackCounter{1};
        std::random_device rd;
        const std::uint64_t seq = fallbackCounter.fetch_add(1, std::memory_order_relaxed);
        for (std::size_t i = filled; i < bytes.size(); ++i) {
            bytes[i] = static_cast<std::uint8_t>((rd() ^ (seq >> ((i & 7u) * 8u))) & 0xFFu);
        }
    }
}

std::string serializeSessionEntry(const SessionEntry& entry)
{
    std::ostringstream os;
    os.imbue(std::locale::classic());
    os << "    ";
    writeJsonString(os, entry.sessionId);
    os << ": {\n      \"lastUsedEpochSec\": " << entry.lastUsedEpochSec << ",\n      \"toplevels\": {\n";

    std::vector<std::string> tlNames;
    tlNames.reserve(entry.toplevels.size());
    for (const auto& [name, _] : entry.toplevels) {
        tlNames.push_back(name);
    }
    std::sort(tlNames.begin(), tlNames.end());

    for (std::size_t ti = 0; ti < tlNames.size(); ++ti) {
        const ToplevelSessionRecord& rec = entry.toplevels.at(tlNames[ti]);
        os << "        ";
        writeJsonString(os, tlNames[ti]);
        os << ": {\"outputName\": ";
        writeJsonString(os, rec.outputName);
        os << ", \"workspaceUuid\": ";
        writeJsonString(os, rec.workspaceUuid);
        os << ", \"workspaceNumber\": " << rec.workspaceNumber;
        if (rec.hasGeometry && !rec.geometry.isEmpty()) {
            os << ", \"geometry\": {\"x\": " << rec.geometry.x << ", \"y\": " << rec.geometry.y
               << ", \"width\": " << rec.geometry.width << ", \"height\": " << rec.geometry.height << "}";
        } else {
            os << ", \"geometry\": null";
        }
        if (rec.hasFloating) {
            os << ", \"floating\": " << (rec.floating ? "true" : "false");
        }
        os << ", \"maximized\": " << (rec.maximized ? "true" : "false")
           << ", \"fullscreen\": " << (rec.fullscreen ? "true" : "false")
           << ", \"minimized\": " << (rec.minimized ? "true" : "false")
           << ", \"tiled\": " << (rec.tiled ? "true" : "false") << ", \"lastUsedEpochSec\": " << rec.lastUsedEpochSec
           << "}";
        if (ti + 1 < tlNames.size()) {
            os << ",";
        }
        os << "\n";
    }

    os << "      }\n    }";
    return os.str();
}

} // namespace

bool SessionStore::isValidIdentifier(std::string_view text, std::size_t maxBytes) noexcept
{
    if (text.empty() || text.size() > maxBytes) {
        return false;
    }
    std::size_t i = 0;
    while (i < text.size()) {
        const unsigned char b0 = static_cast<unsigned char>(text[i]);
        if (b0 < 0x80u) {
            if (b0 < 0x20u || b0 == 0x7Fu) {
                return false;
            }
            ++i;
            continue;
        }
        if (b0 >= 0xC2u && b0 <= 0xDFu) {
            if (i + 1 >= text.size()) {
                return false;
            }
            const unsigned char b1 = static_cast<unsigned char>(text[i + 1]);
            if ((b1 & 0xC0u) != 0x80u) {
                return false;
            }
            i += 2;
            continue;
        }
        if (b0 >= 0xE0u && b0 <= 0xEFu) {
            if (i + 2 >= text.size()) {
                return false;
            }
            const unsigned char b1 = static_cast<unsigned char>(text[i + 1]);
            const unsigned char b2 = static_cast<unsigned char>(text[i + 2]);
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u) {
                return false;
            }
            if (b0 == 0xE0u && b1 < 0xA0u) {
                return false;
            }
            if (b0 == 0xEDu && b1 >= 0xA0u) {
                return false;
            }
            i += 3;
            continue;
        }
        if (b0 >= 0xF0u && b0 <= 0xF4u) {
            if (i + 3 >= text.size()) {
                return false;
            }
            const unsigned char b1 = static_cast<unsigned char>(text[i + 1]);
            const unsigned char b2 = static_cast<unsigned char>(text[i + 2]);
            const unsigned char b3 = static_cast<unsigned char>(text[i + 3]);
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u || (b3 & 0xC0u) != 0x80u) {
                return false;
            }
            if (b0 == 0xF0u && b1 < 0x90u) {
                return false;
            }
            if (b0 == 0xF4u && b1 > 0x8Fu) {
                return false;
            }
            i += 4;
            continue;
        }
        return false;
    }
    return true;
}

std::int64_t SessionStore::currentEpochSeconds() noexcept
{
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::seconds>(now).count();
}

std::filesystem::path SessionStore::defaultStatePath()
{
    if (const char* xdg = std::getenv("XDG_STATE_HOME"); xdg && *xdg != '\0') {
        std::filesystem::path xdgPath(xdg);
        if (xdgPath.is_absolute()) {
            return xdgPath / "phosphor-works" / "phosphor" / "sessions.json";
        }
    }
    if (const char* home = std::getenv("HOME"); home && *home != '\0') {
        std::filesystem::path homePath(home);
        if (homePath.is_absolute()) {
            return homePath / ".local" / "state" / "phosphor-works" / "phosphor" / "sessions.json";
        }
    }
    return {};
}

void SessionStore::setPath(std::filesystem::path path)
{
    m_path = std::move(path);
}

bool SessionStore::load()
{
    if (m_path.empty()) {
        m_sessions.clear();
        return true;
    }

    const int fd = ::open(m_path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        if (errno == ENOENT) {
            m_sessions.clear();
            return true;
        }
        return false;
    }

    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0
        || static_cast<std::uintmax_t>(st.st_size) > kMaxFileBytes) {
        ::close(fd);
        return false;
    }

    std::string content;
    content.reserve(static_cast<std::size_t>(st.st_size));
    std::array<char, 8192> buf{};
    while (true) {
        const ssize_t n = ::read(fd, buf.data(), buf.size());
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            ::close(fd);
            return false;
        }
        if (n == 0) {
            break;
        }
        if (content.size() + static_cast<std::size_t>(n) > kMaxFileBytes) {
            ::close(fd);
            return false;
        }
        content.append(buf.data(), static_cast<std::size_t>(n));
    }
    ::close(fd);

    if (content.empty()) {
        m_sessions.clear();
        return true;
    }

    JsonCursor cur(content);
    if (!cur.consume('{')) {
        return false;
    }
    if (cur.consume('}')) {
        cur.skipWs();
        if (!cur.eof()) {
            return false;
        }
        m_sessions.clear();
        return true;
    }

    bool sawVersion = false;
    std::unordered_map<std::string, SessionEntry, SessionStringHash, std::equal_to<>> parsed;
    while (true) {
        std::string topKey;
        if (!cur.parseString(topKey) || !cur.consume(':')) {
            return false;
        }
        if (topKey == "version") {
            std::int32_t ver = 0;
            if (!cur.parseInt32(ver) || ver != kSchemaVersion) {
                return false;
            }
            sawVersion = true;
        } else if (topKey == "sessions") {
            if (!cur.consume('{')) {
                return false;
            }
            if (!cur.consume('}')) {
                while (true) {
                    std::string sessionId;
                    if (!cur.parseString(sessionId) || !cur.consume(':')) {
                        return false;
                    }
                    SessionEntry entry;
                    if (!parseSessionEntry(cur, sessionId, entry)) {
                        return false;
                    }
                    if (isValidIdentifier(sessionId, kMaxSessionIdBytes)
                        && (parsed.contains(sessionId) || parsed.size() < kMaxSessions)) {
                        parsed.insert_or_assign(std::move(sessionId), std::move(entry));
                    }
                    if (cur.consume(',')) {
                        continue;
                    }
                    if (!cur.consume('}')) {
                        return false;
                    }
                    break;
                }
            }
        } else if (!cur.skipValue()) {
            return false;
        }

        if (cur.consume(',')) {
            continue;
        }
        if (!cur.consume('}')) {
            return false;
        }
        break;
    }

    cur.skipWs();
    if (!cur.eof() || !sawVersion) {
        return false;
    }
    m_sessions = std::move(parsed);
    return true;
}

bool SessionStore::save(const ActivePredicate& isActiveSession)
{
    if (m_path.empty()) {
        return false;
    }

    struct stat existingSt{};
    if (::lstat(m_path.c_str(), &existingSt) == 0) {
        if (!S_ISREG(existingSt.st_mode)) {
            return false;
        }
    } else if (errno != ENOENT) {
        return false;
    }

    std::error_code ec;
    const std::filesystem::path parent = m_path.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            return false;
        }
    }

    struct SerializedSession
    {
        std::string sessionId;
        std::int64_t lastUsedEpochSec = 0;
        bool active = false;
        std::string json;
    };

    const std::string header = "{\n  \"version\": " + std::to_string(kSchemaVersion) + ",\n  \"sessions\": {\n";
    const std::string footer = "  }\n}\n";

    std::vector<SerializedSession> items;
    items.reserve(m_sessions.size());
    for (const auto& [sid, entry] : m_sessions) {
        SerializedSession item;
        item.sessionId = sid;
        item.lastUsedEpochSec = entry.lastUsedEpochSec;
        item.active = isActiveSession ? isActiveSession(sid) : false;
        item.json = serializeSessionEntry(entry);
        items.push_back(std::move(item));
    }
    std::sort(items.begin(), items.end(), [](const SerializedSession& a, const SerializedSession& b) {
        return a.sessionId < b.sessionId;
    });

    auto computePayloadBytes = [&]() -> std::size_t {
        std::size_t total = header.size() + footer.size();
        for (std::size_t i = 0; i < items.size(); ++i) {
            total += items[i].json.size() + 1; // trailing '\n'
            if (i + 1 < items.size()) {
                total += 1; // ','
            }
        }
        return total;
    };

    // Evict oldest inactive sessions first so save() never writes a file exceeding kMaxFileBytes.
    while (computePayloadBytes() > kMaxFileBytes) {
        std::size_t victimIdx = items.size();
        std::int64_t oldestTs = std::numeric_limits<std::int64_t>::max();
        for (std::size_t i = 0; i < items.size(); ++i) {
            if (items[i].active) {
                continue;
            }
            if (victimIdx == items.size() || items[i].lastUsedEpochSec < oldestTs
                || (items[i].lastUsedEpochSec == oldestTs && items[i].sessionId < items[victimIdx].sessionId)) {
                victimIdx = i;
                oldestTs = items[i].lastUsedEpochSec;
            }
        }
        if (victimIdx < items.size()) {
            m_sessions.erase(items[victimIdx].sessionId);
            items.erase(items.begin() + static_cast<std::ptrdiff_t>(victimIdx));
            continue;
        }
        // All remaining sessions are active. Evict the oldest toplevel from the largest remaining session.
        std::size_t largestIdx = items.size();
        std::size_t largestBytes = 0;
        for (std::size_t i = 0; i < items.size(); ++i) {
            const auto it = m_sessions.find(items[i].sessionId);
            if (it != m_sessions.end() && !it->second.toplevels.empty() && items[i].json.size() > largestBytes) {
                largestBytes = items[i].json.size();
                largestIdx = i;
            }
        }
        if (largestIdx == items.size()) {
            return false;
        }
        SessionEntry& targetEntry = m_sessions.at(items[largestIdx].sessionId);
        if (!evictOldestInactiveToplevel(targetEntry, {})) {
            return false;
        }
        items[largestIdx].json = serializeSessionEntry(targetEntry);
    }

    std::string payload;
    payload.reserve(computePayloadBytes());
    payload.append(header);
    for (std::size_t i = 0; i < items.size(); ++i) {
        payload.append(items[i].json);
        if (i + 1 < items.size()) {
            payload.push_back(',');
        }
        payload.push_back('\n');
    }
    payload.append(footer);

    if (payload.size() > kMaxFileBytes) {
        return false;
    }

    std::string tmpl =
        (parent.empty() ? std::filesystem::path(".sessions.json.tmp.XXXXXX") : (parent / ".sessions.json.tmp.XXXXXX"))
            .string();
    const int fd = ::mkostemp(tmpl.data(), O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    if (::fchmod(fd, S_IRUSR | S_IWUSR) != 0) {
        ::close(fd);
        ::unlink(tmpl.c_str());
        return false;
    }
    std::size_t written = 0;
    while (written < payload.size()) {
        const ssize_t n = ::write(fd, payload.data() + written, payload.size() - written);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            ::close(fd);
            ::unlink(tmpl.c_str());
            return false;
        }
        if (n == 0) {
            ::close(fd);
            ::unlink(tmpl.c_str());
            return false;
        }
        written += static_cast<std::size_t>(n);
    }
    while (::fsync(fd) != 0) {
        if (errno == EINTR) {
            continue;
        }
        ::close(fd);
        ::unlink(tmpl.c_str());
        return false;
    }
    if (::close(fd) != 0) {
        ::unlink(tmpl.c_str());
        return false;
    }
    if (::rename(tmpl.c_str(), m_path.c_str()) != 0) {
        ::unlink(tmpl.c_str());
        return false;
    }
    const std::filesystem::path dirToSync = parent.empty() ? std::filesystem::path(".") : parent;
    const int dirFd = ::open(dirToSync.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirFd >= 0) {
        while (::fsync(dirFd) != 0 && errno == EINTR) { }
        ::close(dirFd);
    }
    return true;
}

std::string SessionStore::generateUniqueSessionId(const ActivePredicate& isActiveSession) const
{
    for (int attempt = 0; attempt < 64; ++attempt) {
        std::array<std::uint8_t, 16> bytes{};
        fillRandomBytes(bytes);
        bytes[6] = static_cast<std::uint8_t>((bytes[6] & 0x0Fu) | 0x40u);
        bytes[8] = static_cast<std::uint8_t>((bytes[8] & 0x3Fu) | 0x80u);

        char uuid[37]{};
        std::snprintf(uuid, sizeof(uuid), "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                      bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7], bytes[8],
                      bytes[9], bytes[10], bytes[11], bytes[12], bytes[13], bytes[14], bytes[15]);
        std::string candidate(uuid, 36);
        if (!m_sessions.contains(candidate) && (!isActiveSession || !isActiveSession(candidate))) {
            return candidate;
        }
    }
    static std::atomic<std::uint64_t> fallbackId{1};
    while (true) {
        std::string candidate = "session-" + std::to_string(fallbackId.fetch_add(1, std::memory_order_relaxed));
        if (!m_sessions.contains(candidate) && (!isActiveSession || !isActiveSession(candidate))) {
            return candidate;
        }
    }
}

bool SessionStore::evictOldestInactiveSession(const ActivePredicate& isActiveSession)
{
    std::string victim;
    std::int64_t oldestTs = std::numeric_limits<std::int64_t>::max();
    for (const auto& [sid, entry] : m_sessions) {
        if (isActiveSession && isActiveSession(sid)) {
            continue;
        }
        if (victim.empty() || entry.lastUsedEpochSec < oldestTs
            || (entry.lastUsedEpochSec == oldestTs && sid < victim)) {
            victim = sid;
            oldestTs = entry.lastUsedEpochSec;
        }
    }
    if (victim.empty()) {
        return false;
    }
    m_sessions.erase(victim);
    return true;
}

bool SessionStore::evictOldestInactiveToplevel(SessionEntry& entry, const ActivePredicate& isActiveToplevel)
{
    std::string victim;
    std::int64_t oldestTs = std::numeric_limits<std::int64_t>::max();
    for (const auto& [name, rec] : entry.toplevels) {
        if (isActiveToplevel && isActiveToplevel(name)) {
            continue;
        }
        if (victim.empty() || rec.lastUsedEpochSec < oldestTs || (rec.lastUsedEpochSec == oldestTs && name < victim)) {
            victim = name;
            oldestTs = rec.lastUsedEpochSec;
        }
    }
    if (victim.empty()) {
        return false;
    }
    entry.toplevels.erase(victim);
    return true;
}

bool SessionStore::createSession(std::string_view sessionId, std::int64_t nowEpochSec,
                                 const ActivePredicate& isActiveSession)
{
    if (!isValidIdentifier(sessionId, kMaxSessionIdBytes)) {
        return false;
    }
    if (const auto it = m_sessions.find(sessionId); it != m_sessions.end()) {
        it->second.lastUsedEpochSec = nowEpochSec;
        return true;
    }
    while (m_sessions.size() >= kMaxSessions) {
        if (!evictOldestInactiveSession(isActiveSession)) {
            return false;
        }
    }
    SessionEntry entry{};
    entry.sessionId = std::string(sessionId);
    entry.lastUsedEpochSec = nowEpochSec;
    m_sessions.emplace(entry.sessionId, std::move(entry));
    return true;
}

bool SessionStore::touchSession(std::string_view sessionId, std::int64_t nowEpochSec) noexcept
{
    const auto it = m_sessions.find(sessionId);
    if (it == m_sessions.end()) {
        return false;
    }
    it->second.lastUsedEpochSec = nowEpochSec;
    return true;
}

bool SessionStore::removeSession(std::string_view sessionId)
{
    const auto it = m_sessions.find(sessionId);
    if (it == m_sessions.end()) {
        return false;
    }
    m_sessions.erase(it);
    return true;
}

bool SessionStore::hasSession(std::string_view sessionId) const noexcept
{
    return m_sessions.contains(sessionId);
}

const SessionEntry* SessionStore::findSession(std::string_view sessionId) const noexcept
{
    const auto it = m_sessions.find(sessionId);
    return it != m_sessions.end() ? &it->second : nullptr;
}

bool SessionStore::upsertToplevel(std::string_view sessionId, std::string_view name,
                                  const ToplevelSessionRecord& record, const ActivePredicate& isActiveToplevel)
{
    if (!isValidIdentifier(name, kMaxToplevelNameBytes)) {
        return false;
    }
    const auto sit = m_sessions.find(sessionId);
    if (sit == m_sessions.end()) {
        return false;
    }
    SessionEntry& entry = sit->second;
    if (const auto tit = entry.toplevels.find(name); tit != entry.toplevels.end()) {
        tit->second = record;
        entry.lastUsedEpochSec = std::max(entry.lastUsedEpochSec, record.lastUsedEpochSec);
        return true;
    }
    while (entry.toplevels.size() >= kMaxToplevelsPerSession) {
        if (!evictOldestInactiveToplevel(entry, isActiveToplevel)) {
            return false;
        }
    }
    entry.toplevels.emplace(std::string(name), record);
    entry.lastUsedEpochSec = std::max(entry.lastUsedEpochSec, record.lastUsedEpochSec);
    return true;
}

const ToplevelSessionRecord* SessionStore::findToplevel(std::string_view sessionId,
                                                        std::string_view name) const noexcept
{
    const auto sit = m_sessions.find(sessionId);
    if (sit == m_sessions.end()) {
        return nullptr;
    }
    const auto tit = sit->second.toplevels.find(name);
    return tit != sit->second.toplevels.end() ? &tit->second : nullptr;
}

bool SessionStore::hasToplevel(std::string_view sessionId, std::string_view name) const noexcept
{
    return findToplevel(sessionId, name) != nullptr;
}

bool SessionStore::removeToplevel(std::string_view sessionId, std::string_view name)
{
    const auto sit = m_sessions.find(sessionId);
    if (sit == m_sessions.end()) {
        return false;
    }
    const auto tit = sit->second.toplevels.find(name);
    if (tit == sit->second.toplevels.end()) {
        return false;
    }
    sit->second.toplevels.erase(tit);
    return true;
}

bool SessionStore::renameToplevel(std::string_view sessionId, std::string_view oldName, std::string_view newName,
                                  std::int64_t nowEpochSec)
{
    if (!isValidIdentifier(newName, kMaxToplevelNameBytes)) {
        return false;
    }
    const auto sit = m_sessions.find(sessionId);
    if (sit == m_sessions.end()) {
        return false;
    }
    SessionEntry& entry = sit->second;
    if (oldName == newName) {
        return entry.toplevels.contains(oldName);
    }
    if (entry.toplevels.contains(newName)) {
        return false;
    }
    const auto tit = entry.toplevels.find(oldName);
    if (tit == entry.toplevels.end()) {
        return false;
    }
    ToplevelSessionRecord moved = std::move(tit->second);
    moved.lastUsedEpochSec = nowEpochSec;
    entry.toplevels.erase(tit);
    entry.toplevels.emplace(std::string(newName), std::move(moved));
    entry.lastUsedEpochSec = std::max(entry.lastUsedEpochSec, nowEpochSec);
    return true;
}

} // namespace Phosphor
