// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <core/ColorState.h>
#include <core/OutputConfigStore.h>
#include <core/SessionStore.h>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>
#include <thread>

namespace Phosphor {
namespace {

std::string escapeKeyPart(std::string_view s)
{
    std::string out;
    out.reserve(s.size());
    for (const char c : s) {
        if (c == '|' || c == ',' || c == '\\') {
            out.push_back('\\');
        }
        out.push_back(c);
    }
    return out;
}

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

class JsonCursor
{
public:
    explicit JsonCursor(std::string_view input) noexcept
        : m_s(input)
    {
    }

    void skipWs() noexcept
    {
        while (m_pos < m_s.size() && std::isspace(static_cast<unsigned char>(m_s[m_pos]))) {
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

    bool parseString(std::string& out)
    {
        skipWs();
        if (m_pos >= m_s.size() || m_s[m_pos] != '"') {
            return false;
        }
        ++m_pos;
        out.clear();
        while (m_pos < m_s.size()) {
            const char c = m_s[m_pos++];
            if (c == '"') {
                return true;
            }
            if (c == '\\') {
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
                    if (m_pos + 4 > m_s.size()) {
                        return false;
                    }
                    unsigned code = 0;
                    for (int i = 0; i < 4; ++i) {
                        const char h = m_s[m_pos++];
                        code <<= 4;
                        if (h >= '0' && h <= '9') {
                            code |= static_cast<unsigned>(h - '0');
                        } else if (h >= 'a' && h <= 'f') {
                            code |= static_cast<unsigned>(h - 'a' + 10);
                        } else if (h >= 'A' && h <= 'F') {
                            code |= static_cast<unsigned>(h - 'A' + 10);
                        } else {
                            return false;
                        }
                    }
                    if (code < 0x80) {
                        out.push_back(static_cast<char>(code));
                    } else if (code < 0x800) {
                        out.push_back(static_cast<char>(0xC0 | (code >> 6)));
                        out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
                    } else {
                        out.push_back(static_cast<char>(0xE0 | (code >> 12)));
                        out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
                        out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
                    }
                    break;
                }
                default:
                    return false;
                }
            } else {
                out.push_back(c);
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

    bool parseDouble(double& out)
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
        if (m_pos < m_s.size() && m_s[m_pos] == '.') {
            ++m_pos;
            while (m_pos < m_s.size() && std::isdigit(static_cast<unsigned char>(m_s[m_pos]))) {
                ++m_pos;
                anyDigit = true;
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
        if (!anyDigit) {
            return false;
        }
        const char* const first = m_s.data() + start;
        const char* const last = m_s.data() + m_pos;
        double val = 0.0;
        const auto [ptr, ec] = std::from_chars(first, last, val);
        if (ec != std::errc{} || ptr != last || !std::isfinite(val)) {
            return false;
        }
        out = val;
        return true;
    }

    bool parseInt32(std::int32_t& out)
    {
        double v = 0.0;
        if (!parseDouble(v) || v < -2147483648.0 || v > 2147483647.0) {
            return false;
        }
        out = static_cast<std::int32_t>(std::llround(v));
        return true;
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
        double num = 0.0;
        return parseDouble(num);
    }

private:
    std::string_view m_s;
    std::size_t m_pos = 0;
};

/// Read one value of an entry. A value of another type or out of range counts as no value.
template<typename T>
bool parseField(JsonCursor& cur, T& out, bool (JsonCursor::*parse)(T&))
{
    const JsonCursor start = cur;
    T value{};
    if ((cur.*parse)(value)) {
        out = std::move(value);
        return true;
    }
    cur = start;
    return cur.skipValue();
}

bool parseEntryField(JsonCursor& cur, std::string_view key, StoredOutputEntry& entry)
{
    if (key == "name") {
        return parseField(cur, entry.name, &JsonCursor::parseString);
    }
    if (key == "enabled") {
        return parseField(cur, entry.enabled, &JsonCursor::parseBool);
    }
    if (key == "width") {
        return parseField(cur, entry.width, &JsonCursor::parseInt32);
    }
    if (key == "height") {
        return parseField(cur, entry.height, &JsonCursor::parseInt32);
    }
    if (key == "refreshMilliHz") {
        return parseField(cur, entry.refreshMilliHz, &JsonCursor::parseInt32);
    }
    if (key == "mirrorOf") {
        return parseField(cur, entry.mirrorOf, &JsonCursor::parseString);
    }
    if (key == "x") {
        return parseField(cur, entry.x, &JsonCursor::parseInt32);
    }
    if (key == "y") {
        return parseField(cur, entry.y, &JsonCursor::parseInt32);
    }
    if (key == "scale") {
        return parseField(cur, entry.scale, &JsonCursor::parseDouble);
    }
    if (key == "transform") {
        return parseField(cur, entry.transform, &JsonCursor::parseInt32);
    }
    if (key == "adaptiveSync") {
        return parseField(cur, entry.adaptiveSync, &JsonCursor::parseBool);
    }
    if (key == "vrr") {
        std::string name;
        VrrMode mode = VrrMode::Off;
        const bool isRead = parseField(cur, name, &JsonCursor::parseString);
        if (name == "inherit") {
            entry.vrr.emplace();
        } else if (parseVrrMode(name, mode)) {
            entry.vrr = mode;
        }
        return isRead;
    }
    if (key == "hdr") {
        const JsonCursor start = cur;
        bool isOn = false;
        if (cur.parseBool(isOn)) {
            entry.hdr = isOn;
            return true;
        }
        cur = start;
        return cur.skipValue();
    }
    if (key == "sdrBrightnessNits") {
        double nits = 0.0;
        const bool isRead = parseField(cur, nits, &JsonCursor::parseDouble);
        if (nits >= kMinSdrBrightnessNits && nits <= kMaxSdrBrightnessNits) {
            entry.sdrBrightnessNits = static_cast<float>(nits);
        }
        return isRead;
    }
    if (key == "primary") {
        return parseField(cur, entry.primary, &JsonCursor::parseBool);
    }
    return cur.skipValue();
}

/// Read one entry. One bad value must not cost the rest of the entry, or the other sets of monitors.
bool parseEntry(JsonCursor& cur, StoredOutputEntry& entry)
{
    entry.width = 0;
    entry.height = 0;
    entry.refreshMilliHz = 0;
    entry.scale = 0.0;
    entry.transform = -1;
    constexpr std::int32_t kNoPosition = std::numeric_limits<std::int32_t>::min();
    entry.x = kNoPosition;
    entry.y = kNoPosition;
    if (!cur.consume('{')) {
        return false;
    }
    if (cur.consume('}')) {
        return true;
    }
    while (true) {
        std::string key;
        if (!cur.parseString(key) || !cur.consume(':') || !parseEntryField(cur, key, entry)) {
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
    if (entry.width <= 0 || entry.height <= 0 || entry.refreshMilliHz <= 0) {
        entry.width = 0;
        entry.height = 0;
        entry.refreshMilliHz = 0;
    }
    if (!std::isfinite(entry.scale) || entry.scale <= 0.0) {
        entry.scale = 0.0;
    }
    if (entry.transform < 0 || entry.transform > 7) {
        entry.transform = -1;
    }
    if (entry.x == kNoPosition || entry.y == kNoPosition) {
        entry.hasPosition = false;
        entry.x = 0;
        entry.y = 0;
    }
    return true;
}

bool parseEntries(JsonCursor& cur, std::vector<StoredOutputEntry>& entries)
{
    if (!cur.consume('[')) {
        return false;
    }
    if (cur.consume(']')) {
        return true;
    }
    while (true) {
        StoredOutputEntry entry;
        if (!parseEntry(cur, entry)) {
            return false;
        }
        if (!entry.name.empty() && !std::ranges::contains(entries, entry.name, &StoredOutputEntry::name)) {
            entries.push_back(std::move(entry));
        }
        if (cur.consume(',')) {
            continue;
        }
        return cur.consume(']');
    }
}

bool parseMonitorSet(JsonCursor& cur, StoredOutputProfile& profile)
{
    if (!cur.consume('{')) {
        return false;
    }
    if (cur.consume('}')) {
        return true;
    }
    while (true) {
        std::string key;
        if (!cur.parseString(key) || !cur.consume(':')) {
            return false;
        }
        if (key == "outputs" ? !parseEntries(cur, profile.outputs) : !cur.skipValue()) {
            return false;
        }
        if (cur.consume(',')) {
            continue;
        }
        return cur.consume('}');
    }
}

/// Holds the lock file of @p path. The file itself cannot have the lock, because a write replaces it. A process that
/// stopped with the lock must not stop this one for long, so after a second the write goes on without it.
class FileLock
{
public:
    explicit FileLock(const std::filesystem::path& path)
        : m_fd(::open((path.string() + ".lock").c_str(), O_CREAT | O_RDWR | O_CLOEXEC, S_IRUSR | S_IWUSR))
    {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        while (m_fd >= 0 && ::flock(m_fd, LOCK_EX | LOCK_NB) != 0 && std::chrono::steady_clock::now() < end) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    ~FileLock()
    {
        if (m_fd >= 0) {
            ::close(m_fd);
        }
    }
    FileLock(const FileLock&) = delete;
    FileLock& operator=(const FileLock&) = delete;

private:
    int m_fd = -1;
};

} // namespace

std::string OutputConfigStore::makeMonitorSetKey(const std::vector<OutputIdentity>& identities)
{
    std::vector<std::string> tokens;
    tokens.reserve(identities.size());
    for (const OutputIdentity& id : identities) {
        std::string tok = escapeKeyPart(id.name);
        if (!id.make.empty() || !id.model.empty() || !id.serial.empty()) {
            tok.push_back('|');
            tok.append(escapeKeyPart(id.make));
            tok.push_back('|');
            tok.append(escapeKeyPart(id.model));
            tok.push_back('|');
            tok.append(escapeKeyPart(id.serial));
        }
        tokens.push_back(std::move(tok));
    }
    std::sort(tokens.begin(), tokens.end());
    std::string key;
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        if (i > 0) {
            key.push_back(',');
        }
        key.append(tokens[i]);
    }
    return key;
}

std::filesystem::path OutputConfigStore::defaultStatePath()
{
    std::filesystem::path path = SessionStore::defaultStatePath();
    if (!path.empty()) {
        path.replace_filename("outputs.json");
    }
    return path;
}

void OutputConfigStore::setPath(std::filesystem::path path)
{
    m_path = std::move(path);
}

bool OutputConfigStore::load()
{
    if (m_path.empty()) {
        m_profiles.clear();
        return true;
    }
    std::error_code ec;
    if (!std::filesystem::exists(m_path, ec)) {
        if (ec) {
            return false;
        }
        m_profiles.clear();
        return true;
    }
    if (!std::filesystem::is_regular_file(m_path, ec) || ec) {
        return false;
    }
    constexpr std::uintmax_t kMaxConfigBytes = 1024ULL * 1024ULL;
    const std::uintmax_t fileSize = std::filesystem::file_size(m_path, ec);
    if (ec || fileSize > kMaxConfigBytes) {
        return false;
    }
    std::ifstream ifs(m_path, std::ios::binary);
    if (!ifs.is_open()) {
        return false;
    }
    std::string content(static_cast<std::size_t>(fileSize), '\0');
    if (fileSize > 0 && !ifs.read(content.data(), static_cast<std::streamsize>(fileSize))) {
        return false;
    }
    if (content.empty()) {
        m_profiles.clear();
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
        m_profiles.clear();
        return true;
    }

    std::unordered_map<std::string, StoredOutputProfile, TransparentStringHash, std::equal_to<>> parsed;
    while (true) {
        std::string topKey;
        if (!cur.parseString(topKey) || !cur.consume(':')) {
            return false;
        }
        if (topKey == "monitorSets") {
            if (!cur.consume('{')) {
                return false;
            }
            if (!cur.consume('}')) {
                while (true) {
                    std::string profileKey;
                    if (!cur.parseString(profileKey) || !cur.consume(':')) {
                        return false;
                    }
                    StoredOutputProfile prof;
                    prof.monitorSetKey = profileKey;
                    if (!parseMonitorSet(cur, prof)) {
                        return false;
                    }
                    parsed.insert_or_assign(profileKey, std::move(prof));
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
    if (!cur.eof()) {
        return false;
    }
    m_profiles = std::move(parsed);
    return true;
}

bool OutputConfigStore::save() const
{
    if (m_path.empty()) {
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

    std::vector<std::string> keys;
    keys.reserve(m_profiles.size());
    for (const auto& [k, _] : m_profiles) {
        keys.push_back(k);
    }
    std::sort(keys.begin(), keys.end());

    std::ostringstream os;
    os.imbue(std::locale::classic());
    os << std::setprecision(12);
    os << "{\n  \"version\": 1,\n  \"monitorSets\": {\n";
    for (std::size_t pi = 0; pi < keys.size(); ++pi) {
        const StoredOutputProfile& prof = m_profiles.at(keys[pi]);
        os << "    ";
        writeJsonString(os, prof.monitorSetKey);
        os << ": {\"outputs\": [\n";
        for (std::size_t ei = 0; ei < prof.outputs.size(); ++ei) {
            const StoredOutputEntry& e = prof.outputs[ei];
            const double safeScale = std::isfinite(e.scale) ? e.scale : 0.0;
            os << "      {\"name\": ";
            writeJsonString(os, e.name);
            os << ", \"enabled\": " << (e.enabled ? "true" : "false") << ", \"width\": " << e.width
               << ", \"height\": " << e.height << ", \"refreshMilliHz\": " << e.refreshMilliHz;
            if (e.hasPosition) {
                os << ", \"x\": " << e.x << ", \"y\": " << e.y;
            }
            if (!e.mirrorOf.empty()) {
                os << ", \"mirrorOf\": ";
                writeJsonString(os, e.mirrorOf);
            }
            os << ", \"scale\": " << safeScale << ", \"transform\": " << e.transform
               << ", \"adaptiveSync\": " << (e.adaptiveSync ? "true" : "false");
            if (e.vrr) {
                os << ", \"vrr\": \"" << (*e.vrr ? vrrModeName(**e.vrr) : "inherit") << '"';
            }
            if (e.hdr) {
                os << ", \"hdr\": " << (*e.hdr ? "true" : "false");
            }
            if (e.sdrBrightnessNits) {
                os << ", \"sdrBrightnessNits\": " << *e.sdrBrightnessNits;
            }
            if (e.primary) {
                os << ", \"primary\": true";
            }
            os << "}";
            if (ei + 1 < prof.outputs.size()) {
                os << ",";
            }
            os << "\n";
        }
        os << "    ]}";
        if (pi + 1 < keys.size()) {
            os << ",";
        }
        os << "\n";
    }
    os << "  }\n}\n";

    const std::string payload = os.str();
    std::string tmpl = (parent / ".outputs.json.tmp.XXXXXX").string();
    const int fd = ::mkstemp(tmpl.data());
    if (fd < 0) {
        return false;
    }
    (void)::fchmod(fd, S_IRUSR | S_IWUSR);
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
    return true;
}

bool OutputConfigStore::saveProfile(StoredOutputProfile profile)
{
    std::error_code ec;
    std::filesystem::create_directories(m_path.parent_path(), ec); // For the lock. save() reports a failure.
    const FileLock lock(m_path);
    OutputConfigStore next;
    next.setPath(m_path);
    if (!next.load()) {
        next.m_profiles = m_profiles; // The file is damaged, and the write replaces it.
    }
    next.setProfile(std::move(profile));
    if (!next.save()) {
        return false;
    }
    m_profiles = std::move(next.m_profiles);
    return true;
}

void OutputConfigStore::setProfile(StoredOutputProfile profile)
{
    if (profile.monitorSetKey.empty()) {
        return;
    }
    std::string key = profile.monitorSetKey;
    m_profiles.insert_or_assign(std::move(key), std::move(profile));
}

const StoredOutputProfile* OutputConfigStore::findProfile(std::string_view monitorSetKey) const noexcept
{
    const auto it = m_profiles.find(monitorSetKey);
    return it != m_profiles.end() ? &it->second : nullptr;
}

} // namespace Phosphor
