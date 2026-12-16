// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

/**
 * @file Trace.h
 * @brief Qt-free opt-in Tracy CPU profiling macros for Phosphor (workspace#116).
 *
 * Compiles to zero-overhead no-ops unless configured with -DPHOSPHOR_TRACY=ON
 * (which defines PHOSPHOR_TRACY_ENABLED and TRACY_ENABLE).
 */

#if defined(PHOSPHOR_TRACY_ENABLED) && defined(TRACY_ENABLE)

#include <cstdint>

#include <tracy/Tracy.hpp>

#define PHOSPHOR_FRAME_MARK FrameMark
#define PHOSPHOR_FRAME_MARK_NAMED(name) FrameMarkNamed(name)
#define PHOSPHOR_ZONE_SCOPED ZoneScoped
#define PHOSPHOR_ZONE_SCOPED_N(name) ZoneScopedN(name)
#define PHOSPHOR_ZONE_VALUE(val) ZoneValue(static_cast<std::uint64_t>(val))
#define PHOSPHOR_PLOT(name, val) TracyPlot(name, val)

#else

#define PHOSPHOR_FRAME_MARK ((void)0)
#define PHOSPHOR_FRAME_MARK_NAMED(name) ((void)0)
#define PHOSPHOR_ZONE_SCOPED ((void)0)
#define PHOSPHOR_ZONE_SCOPED_N(name) ((void)0)
#define PHOSPHOR_ZONE_VALUE(val) ((void)0)
#define PHOSPHOR_PLOT(name, val) ((void)0)

#endif
