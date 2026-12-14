// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <core/Compositor.h>

#include <charconv>
#include <cmath>
#include <string>
#include <utility>

namespace Phosphor {

namespace {

constexpr double MinOutputScale = 0.1;
constexpr double MaxOutputScale = 16.0;

bool parseInt32(std::string_view sv, std::int32_t& out) noexcept
{
    if (sv.empty()) {
        return false;
    }
    const char* begin = sv.data();
    const char* end = sv.data() + sv.size();
    auto [ptr, ec] = std::from_chars(begin, end, out);
    return ec == std::errc{} && ptr == end;
}

bool parseValidScale(std::string_view sv, double& out) noexcept
{
    if (sv.empty()) {
        return false;
    }
    // Reject leading whitespace or signs before std::from_chars.
    const char first = sv.front();
    if (first < '0' || first > '9') {
        return false;
    }
    double val = 0.0;
    const char* begin = sv.data();
    const char* end = sv.data() + sv.size();
    auto [ptr, ec] = std::from_chars(begin, end, val, std::chars_format::fixed);
    if (ec != std::errc{} || ptr != end || !std::isfinite(val) || val < MinOutputScale || val > MaxOutputScale) {
        return false;
    }
    out = val;
    return true;
}

} // namespace

std::optional<OutputSpec> parseOutputSpec(std::string_view spec)
{
    if (spec.empty()) {
        return std::nullopt;
    }

    OutputSpec result;

    // Optional position suffix "+x,y"
    const std::size_t plusPos = spec.find('+');
    std::string_view mainPart = spec;
    if (plusPos != std::string_view::npos) {
        mainPart = spec.substr(0, plusPos);
        const std::string_view posPart = spec.substr(plusPos + 1);
        const std::size_t commaPos = posPart.find(',');
        if (commaPos == std::string_view::npos) {
            return std::nullopt;
        }
        if (!parseInt32(posPart.substr(0, commaPos), result.x) || !parseInt32(posPart.substr(commaPos + 1), result.y)) {
            return std::nullopt;
        }
        result.hasExplicitPosition = true;
    }

    // Optional scale suffix "@scale"
    const std::size_t atPos = mainPart.find('@');
    std::string_view sizePart = mainPart;
    if (atPos != std::string_view::npos) {
        sizePart = mainPart.substr(0, atPos);
        const std::string_view scalePart = mainPart.substr(atPos + 1);
        if (!parseValidScale(scalePart, result.scale)) {
            return std::nullopt;
        }
        result.hasExplicitScale = true;
    }

    // Required "WxH"
    const std::size_t xPos = sizePart.find('x');
    if (xPos == std::string_view::npos) {
        return std::nullopt;
    }
    if (!parseInt32(sizePart.substr(0, xPos), result.width) || !parseInt32(sizePart.substr(xPos + 1), result.height)) {
        return std::nullopt;
    }
    if (result.width <= 0 || result.height <= 0) {
        return std::nullopt;
    }
    return result;
}

HeadlessBackend::HeadlessBackend(std::vector<OutputSpec> specs)
    : m_specs(std::move(specs))
{
    if (m_specs.empty()) {
        OutputSpec defaultOut;
        defaultOut.name = "HEADLESS-1";
        m_specs.push_back(std::move(defaultOut));
    }
}

bool HeadlessBackend::start(Compositor& compositor)
{
    if (!m_outputIds.empty()) {
        stop(compositor);
    }
    m_outputIds.reserve(m_specs.size());

    std::size_t index = 1;
    for (OutputSpec spec : m_specs) {
        if (spec.name.empty()) {
            spec.name = "HEADLESS-" + std::to_string(index);
        }
        ++index;
        const OutputId id = compositor.addOutput(spec);
        if (!id.isValid()) {
            stop(compositor);
            return false;
        }
        m_outputIds.push_back(id);
    }
    return true;
}

void HeadlessBackend::stop(Compositor& compositor)
{
    for (const OutputId id : m_outputIds) {
        compositor.removeOutput(id);
    }
    m_outputIds.clear();
}

} // namespace Phosphor
