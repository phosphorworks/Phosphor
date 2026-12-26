// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QStringList>

#include <cstdint>

namespace Phosphor {

struct PluginsConfig
{
    static constexpr std::int32_t kMinTimeoutMs = 10;
    static constexpr std::int32_t kMaxTimeoutMs = 5000;
    static constexpr std::int32_t kDefaultTimeoutMs = 100;
    static constexpr std::int32_t kMinMemoryCapMiB = 1;
    static constexpr std::int32_t kMaxMemoryCapMiB = 256;
    static constexpr std::int32_t kDefaultMemoryCapMiB = 16;

    bool enabled = true;
    QStringList paths;
    QStringList disabled;
    std::int32_t timeoutMs = kDefaultTimeoutMs;
    std::int32_t memoryCapMiB = kDefaultMemoryCapMiB;
};

} // namespace Phosphor
